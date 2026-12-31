// SPDX-License-Identifier: GPL-3.0-or-later
// [i2p-1] A torrent that is "only over I2P" in the download engine: no other network hears of it.
#include <QtTest/QTest>
#include <QtCore/QDir>

#include "core/dao.h"
#include "engine_env.h"
#include "mx/i2p.h"

using namespace mx;
using namespace mx::etest;

namespace {
struct I2pBackend : FakeTorrentBackend {
    QHash<QString, I2pMode> modes;
    QStringList openAdds;   // what was added without "only"
    QString addTorrentI2p(const QString &uri, const QByteArray &file, const QString &dir, bool paused, const QList<int> &wanted, I2pMode mode, QString *error) override
    {
        const QString id = FakeTorrentBackend::addTorrent(uri, file, dir, paused, wanted, error);
        modes.insert(id, mode);
        if (mode != I2pMode::Only) openAdds << id;
        return id;
    }
    QString addTorrent(const QString &uri, const QByteArray &file, const QString &dir, bool paused, const QList<int> &wanted, QString *error) override
    { return addTorrentI2p(uri, file, dir, paused, wanted, I2pMode::Off, error); }
    I2pMode torrentI2pMode(const QString &id) const override { return modes.value(id); }
    bool setTorrentI2pMode(const QString &id, I2pMode m) override
    {
        if (refuse) return false;   // [i2p-616] the session says no (a rename, its record not written)
        modes.insert(id, m);
        ++switches;
        return true;
    }
    bool refuse = false;
    int switches = 0;
    // [net-612] a move of its files: taken, its end told only by moveDone() (a move that runs, or that the session put off)
    QStringList moves;
    bool moveStorage(const QString &id, const QString &dir) override
    {
        if (!active.contains(id)) return false;
        moves << dir;
        return true;
    }
    void moveDone(const QString &id, const QString &dir)
    {
        active[id].savePath = dir;
        emit events->torrentStorageMoved(id, dir, true, QString());
    }
    QSet<QString> ran;   // ran openly
    TorrentSnapshot snapshot(const QString &id) const override
    {
        TorrentSnapshot s = FakeTorrentBackend::snapshot(id);
        s.ranOpenly = ran.contains(id);
        return s;
    }
};
} // namespace

class TstEngineI2p : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { registerMetaTypes(); }
    void defaultModeAndNoOtherNetwork();
    void refusesTheWeb();
    void changingTheMode();
    void refusedOnlySharesAgain();   // [i2p-616]
    void upgradeKeepsOnlyFilesOut();   // [rev-unshared-617]
    void cutMoveKeepsItsMark();        // [unshared-617] round 3
    void unreadableRecordListsNothing();   // [unshared-617] round 2
    void sharedTopStaysKeptOut();          // [unshared-617] round 2
    void removedOnlyLetsItsMarksGo();      // [unshared-617] round 2
    void noSwitchWhileItsFilesMove();
    void moveAskedAgainAfterAStop();
};

void TstEngineI2p::defaultModeAndNoOtherNetwork()
{
    Env env(QStringLiteral("i2p-only"), true);
    const QByteArray data = randomBytes(600000, 11);
    TestPlugin *ed2k = env.addPlugin(Net::ED2K, NetworkPlugin::CanFindSources | NetworkPlugin::CanFetchRanges | NetworkPlugin::CanSearch | NetworkPlugin::CanHashLinks);
    TestPlugin *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    // [ed3k-12] ed3k, on by default from 6.02: a clear-net network like the others, so nothing of it either
    TestPlugin *ed3k = env.addPlugin(Net::Ed3k, NetworkPlugin::CanFindSources | NetworkPlugin::CanFetchRanges | NetworkPlugin::CanSearch);
    SourceConfig c;
    c.data = data;
    ed2k->onFind = {ed2k->addSource(QStringLiteral("ed2k-peer"), c)};
    ed3k->onFind = {ed3k->addSource(QStringLiteral("ed3k-peer"), c)};
    I2pBackend be;
    const QString tid = be.makeTorrent(QStringLiteral("big_buck_bunny.bin"), {{QStringLiteral("big_buck_bunny.bin"), data}}, 32768);
    env.settings.setValue(QString(keys::i2p::TorrentMode), QStringLiteral("only"));
    env.engineUp(&be);

    // the request knows other hashes, a web seed and sources of other networks
    DownloadRequest req;
    req.uri = QStringLiteral("magnet:?xt=urn:btih:") + tid + QStringLiteral("&ws=http://mirror.example.test/f&xs=http://x.example.test/f.torrent");
    req.hashes = hashesOf(data, 7);
    req.size = data.size();
    req.sources = {http->addSource(QStringLiteral("http://mirror.example.test/f"), c)};
    const QString id = env.engine->download(req);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE(env.info(id).i2pMode, int(I2pMode::Only));
    QTRY_VERIFY(be.active.value(tid).metadata);
    // everything that brings sources or links later
    ed2k->emitSources(id, ed2k->onFind);
    ed3k->emitSources(id, ed3k->onFind);
    ed2k->emitHashLinks(req.hashes, req.hashes, data.size());
    env.engine->findMoreSources(id);
    env.engine->retry(id);
    QTest::qWait(1500);
    auto nothing = [&] {
        QCOMPARE(ed2k->findCalls.size() + ed3k->findCalls.size(), 0);
        QCOMPARE(ed2k->stats.size() + http->stats.size() + ed3k->stats.size(), 0);
        QCOMPARE(be.openAdds, QStringList());
        QVERIFY(env.info(id).sources.isEmpty() || env.info(id).sources.first().net == Net::BitTorrent);
    };
    nothing();
    // a restart of OctoMX and Restart Download keep it so
    env.engineDown(true);
    be.active.remove(tid);
    env.engineUp(&be);
    QTRY_VERIFY(be.active.contains(tid));
    QCOMPARE(be.modes.value(tid), I2pMode::Only);
    QVERIFY(env.engine->restartDownload(id));
    QTRY_VERIFY(be.active.contains(tid));
    QCOMPARE(env.info(id).i2pMode, int(I2pMode::Only));
    // complete: its file lies in the shared incoming folder and is not shared
    env.library->addFolder(env.root + QStringLiteral("/incoming"));
    be.active[tid].peerPiecesPerTick = 20;
    QVERIFY(env.waitDone(id, 20000));
    env.library->rescan();
    QTest::qWait(2500);
    QCOMPARE(env.library->sharedFiles().size(), 0);
    nothing();
}

void TstEngineI2p::refusesTheWeb()
{
    Env env(QStringLiteral("i2p-web"));
    I2pBackend be;
    env.engineUp(&be);
    QSignalSpy why(env.engine.get(), &TransferService::downloadNotStarted);
    DownloadRequest req;
    req.uri = QStringLiteral("http://site.example.test/ubuntu.torrent");
    req.i2pMode = int(I2pMode::Only);
    QVERIFY(env.engine->download(req).isEmpty());
    QCOMPARE(why.size(), 1);
    QVERIFY(be.modes.isEmpty());
}

void TstEngineI2p::changingTheMode()
{
    Env env(QStringLiteral("i2p-change"), true);
    const QByteArray data = randomBytes(300000, 12);
    TestPlugin *ed2k = env.addPlugin(Net::ED2K, NetworkPlugin::CanFindSources | NetworkPlugin::CanFetchRanges);
    I2pBackend be;
    const QString tid = be.makeTorrent(QStringLiteral("a.bin"), {{QStringLiteral("a.bin"), data}}, 32768);
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + tid);
    QTRY_VERIFY(ed2k->findCalls.size() > 0);
    QCOMPARE(env.info(id).i2pMode, int(I2pMode::Off));
    QVERIFY(env.engine->setI2pMode(id, int(I2pMode::Only)));
    QCOMPARE(be.modes.value(tid), I2pMode::Only);
    const int before = int(ed2k->findCalls.size());
    env.engine->findMoreSources(id);
    QTest::qWait(500);
    QCOMPARE(ed2k->findCalls.size(), before);
    QVERIFY(env.engine->setI2pMode(id, int(I2pMode::Off)));
    QTRY_VERIFY(ed2k->findCalls.size() > before);
    // third round, T1: once it ran openly the row says so. [i2p-616] issue #70: it becomes "only" all the same (the
    // window asks first), its other networks stopped as for any other, and the row keeps saying that it ran openly
    // only while it is not "only"
    QVERIFY(!env.info(id).i2pOnlyClosed);
    be.ran << tid;
    QTRY_VERIFY(env.info(id).i2pOnlyClosed);
    const int open = int(ed2k->findCalls.size());
    QVERIFY(env.engine->setI2pMode(id, int(I2pMode::Only)));
    QCOMPARE(be.modes.value(tid), I2pMode::Only);
    QCOMPARE(env.info(id).i2pMode, int(I2pMode::Only));
    QTRY_VERIFY(!env.info(id).i2pOnlyClosed);
    env.engine->findMoreSources(id);
    QTest::qWait(500);
    QCOMPARE(int(ed2k->findCalls.size()), open);
    QVERIFY(!env.engine->setI2pMode(QStringLiteral("nothing"), 1));
}

// [i2p-616] round 3: a change to "only" that the session refuses: the files it took out of the shared files are shared
// again; an exclusion that was there before it stays
void TstEngineI2p::refusedOnlySharesAgain()
{
    Env env(QStringLiteral("i2p-refused"), true);
    const QByteArray data = randomBytes(300000, 14);
    I2pBackend be;
    const QString tid = be.makeTorrent(QStringLiteral("c.bin"), {{QStringLiteral("c.bin"), data}}, 32768);
    env.library->addFolder(env.root + QStringLiteral("/incoming"));
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + tid);
    QTRY_VERIFY(be.active.value(tid).metadata);
    be.active[tid].peerPiecesPerTick = 20;
    QVERIFY(env.waitDone(id, 20000));
    const QString file = QDir::cleanPath(env.root + QStringLiteral("/incoming/c.bin"));
    env.library->rescan();
    QTRY_COMPARE_WITH_TIMEOUT(env.library->sharedFiles().size(), 1, 20000);
    be.refuse = true;
    QVERIFY(!env.engine->setI2pMode(id, int(I2pMode::Only)));
    QCOMPARE(be.modes.value(tid), I2pMode::Off);
    QCOMPARE(env.library->excludedPaths(), QStringList());   // the exclusion it made is gone again
    QVERIFY(!env.library->keptOut(file));   // [unshared-617] and its mark
    QVERIFY(env.library->unsharedPaths().isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(env.library->sharedFiles().size(), 1, 20000);   // and the file is shared again
    // unshared by the user before: it stays so
    env.library->unshareFile(file);
    QTRY_COMPARE(env.library->sharedFiles().size(), 0);
    QCOMPARE(env.library->unsharedPaths().size(), 1);   // [unshared-617] a greyed row of Shared Files
    QVERIFY(!env.engine->setI2pMode(id, int(I2pMode::Only)));
    QCOMPARE(env.library->excludedPaths(), QStringList{file});
    QVERIFY(!env.library->keptOut(file));   // [unshared-617] the user's, listed as before the refused change
    QTRY_COMPARE(env.library->unsharedPaths().size(), 1);
    // and when the session takes it: the files stay out
    env.library->reshareFile(file);
    QTRY_COMPARE_WITH_TIMEOUT(env.library->sharedFiles().size(), 1, 20000);
    be.refuse = false;
    QVERIFY(env.engine->setI2pMode(id, int(I2pMode::Only)));
    QCOMPARE(env.library->excludedPaths(), QStringList{file});
    // [unshared-617] kept out by OctoMX: never a greyed row with Share Again (it would be offered openly)
    QVERIFY(env.library->keptOut(file));
    QTest::qWait(300);
    QVERIFY(env.library->unsharedPaths().isEmpty());
    // no longer only over I2P: its files stay unshared, and are listed now among the unshared files the user may share
    QVERIFY(env.engine->setI2pMode(id, int(I2pMode::Off)));
    QCOMPARE(env.library->excludedPaths(), QStringList{file});
    QVERIFY(!env.library->keptOut(file));
    QTRY_COMPARE(env.library->unsharedPaths().size(), 1);
}

// [rev-unshared-617] a profile of 6.16: the file of a finished torrent that runs only over I2P was taken out of the shared
// files without the mark of 6.17 (kv libraryKeptOut). After the upgrade, while the torrent is still only over I2P, it must
// not be a greyed row of Shared Files (whose Share Again would offer it openly). A finished torrent never runs
// unshareHidden() at a start (only at its metadata, its completion, a move or a change of its mode)
void TstEngineI2p::upgradeKeepsOnlyFilesOut()
{
    Env env(QStringLiteral("i2p-upgrade"), true);
    const QByteArray data = randomBytes(300000, 15);
    I2pBackend be;
    const QString tid = be.makeTorrent(QStringLiteral("d.bin"), {{QStringLiteral("d.bin"), data}}, 32768);
    env.library->addFolder(env.root + QStringLiteral("/incoming"));
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + tid);
    QTRY_VERIFY(be.active.value(tid).metadata);
    be.active[tid].peerPiecesPerTick = 20;
    QVERIFY(env.waitDone(id, 20000));
    const QString file = QDir::cleanPath(env.root + QStringLiteral("/incoming/d.bin"));
    env.library->rescan();
    QTRY_COMPARE_WITH_TIMEOUT(env.library->sharedFiles().size(), 1, 20000);
    QVERIFY(env.engine->setI2pMode(id, int(I2pMode::Only)));
    QVERIFY(env.library->keptOut(file));
    // the profile as 6.16 left it: the exclusion, no mark
    env.engineDown(true);
    env.library->stop(2000);
    env.library.reset();
    KvStore(env.db.get()).remove(QStringLiteral("libraryKeptOut"), file);
    env.library = std::make_unique<Library>(&env.settings, env.db.get());
    env.libraryStarted = false;
    QSignalSpy listed(env.library.get(), &Library::scanListed);
    be.holdSnapshots = true;   // [unshared-617] round 3: as the real session, which tells of its torrents later
    env.engineUp(&be);
    QTRY_COMPARE(env.info(id).i2pMode, int(I2pMode::Only));
    QCOMPARE(env.library->excludedPaths(), QStringList{file});
    // [libfix-618] the first scan has listed the shared folders. Since issue 77 it waits for the hash cache, and by then
    // the engine's load has marked the file (keptOutAtLoad): a marked path is not looked at (unsharedToLook), so the
    // look of an unshared path that 6.17 made here may not come; any look's answer comes before the scan lists
    QTRY_VERIFY_WITH_TIMEOUT(listed.count() > 0, 20000);
    QTest::qWait(500);   // queued answers
    QVERIFY2(env.library->unsharedPaths().isEmpty(), "a file of a torrent that runs only over I2P is listed with Share Again");
    be.giveSnapshots();
    QTest::qWait(300);
    QVERIFY(env.library->keptOut(file));
    QVERIFY(env.library->unsharedPaths().isEmpty());
}

// [unshared-617] round 3: a torrent only over I2P moved with Change Destination (a finished one cannot be: Download::setTarget),
// OctoMX closed during the move, which the session finished meanwhile. At the next start the session tells of it late (its
// snapshot): the load marks the place the cut move went to (Download::movePlace), and the take-up of the move found done
// marks the place the record points to then (also when the mark went in between): never a greyed row with Share Again
// while the torrent is only over I2P
void TstEngineI2p::cutMoveKeepsItsMark()
{
    Env env(QStringLiteral("i2p-cutmove"), true);
    const QByteArray data = randomBytes(300000, 16);
    I2pBackend be;
    const QString tid = be.makeTorrent(QStringLiteral("m.bin"), {{QStringLiteral("m.bin"), data}}, 32768);
    env.library->addFolder(env.root + QStringLiteral("/incoming"));
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + tid);
    QTRY_VERIFY(be.active.value(tid).metadata);
    QTRY_VERIFY(!env.info(id).savePath.isEmpty());
    const QString toDir = QDir::cleanPath(env.root + QStringLiteral("/incoming/moved"));
    const QString to = toDir + QStringLiteral("/m.bin");
    QVERIFY(env.engine->setI2pMode(id, int(I2pMode::Only)));
    QVERIFY(env.engine->setDownloadTarget(id, toDir, QString()));
    QCOMPARE(be.moves, QStringList{toDir});
    QVERIFY(env.library->keptOut(to));   // (unshareHidden at the move: the place it goes to)
    env.engineDown(true);   // closed during the move
    // the session finished the move meanwhile (what it had of the file is there now)
    QVERIFY(QDir().mkpath(toDir));
    {
        QFile f(to);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(data.left(65536));
    }
    be.active[tid].savePath = toDir;
    env.library->stop(2000);
    env.library.reset();
    env.library = std::make_unique<Library>(&env.settings, env.db.get());
    env.libraryStarted = false;
    be.holdSnapshots = true;
    env.engineUp(&be);
    QVERIFY2(env.library->keptOut(to), "the place of the cut move was let go at the load");
    QVERIFY(env.library->waitIdle(20000));   // the first scan and its look
    QTest::qWait(500);
    QVERIFY2(env.library->unsharedPaths().isEmpty(), "a file of a torrent only over I2P is listed with Share Again");
    // the mark gone in between: the take-up of the move found done makes it where the record points to now
    env.library->releaseKeptOut({to});
    be.giveSnapshots();
    QTRY_COMPARE(QDir::cleanPath(env.engine->debugInfo(id).value(QStringLiteral("saveDir")).toString()), toDir);
    QVERIFY2(env.library->keptOut(to), "no mark where the torrent is after the cut move was found done");
    QCOMPARE(env.info(id).i2pMode, int(I2pMode::Only));
    QTest::qWait(500);
    QVERIFY(env.library->unsharedPaths().isEmpty());
}

// [unshared-617] round 2: Shared Files lists no unshared file before the engine has made the marks of what torrents only
// over I2P keep out (DownloadEngine's constructor makes the library wait, start() lets it list after its load); a download
// whose stored state cannot be read may be such a torrent: nothing is listed in that session
void TstEngineI2p::unreadableRecordListsNothing()
{
    Env env(QStringLiteral("i2p-unread"), true);
    const QString file = QDir::cleanPath(env.root + QStringLiteral("/incoming/mine.bin"));
    QDir().mkpath(env.root + QStringLiteral("/incoming"));
    {
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(randomBytes(5000, 3));
    }
    env.library->addFolder(env.root + QStringLiteral("/incoming"));
    env.engineUp(nullptr);
    QTRY_COMPARE_WITH_TIMEOUT(env.library->sharedFiles().size(), 1, 20000);
    env.library->unshareFile(file);
    QTRY_COMPARE(env.library->unsharedPaths().size(), 1);   // the user's: listed (the engine has said so)
    env.engineDown(true);
    // a record of a download whose state cannot be read
    {
        DownloadRecord r;
        r.id = QStringLiteral("unread");
        r.name = QStringLiteral("unread.bin");
        r.size = 1000;
        r.state = int(TransferState::Paused);
        r.engineState = QByteArrayLiteral("not a state");
        QVERIFY(DownloadsDao(env.db.get()).upsert(r));
    }
    env.library->stop(2000);
    env.library.reset();
    env.library = std::make_unique<Library>(&env.settings, env.db.get());
    env.libraryStarted = false;
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("could not be read: Shared Files lists no unshared files")));
    env.engineUp(nullptr);
    QVERIFY(env.library->keptOutWaits());
    QTRY_VERIFY_WITH_TIMEOUT(env.library->unsharedLooksForTest() > 0, 20000);   // the first scan's look
    QTest::qWait(500);
    QVERIFY2(env.library->unsharedPaths().isEmpty(), "listed while a download's I2P mode is not known");
    QCOMPARE(env.library->excludedPaths(), QStringList{file});   // (still unshared)
}

// [unshared-617] round 2: two torrents only over I2P whose folders have one name in one folder (the second one's files go
// into the first one's folder) share the mark of that folder: the one that leaves "only" leaves it marked, the last one
// lets it go
void TstEngineI2p::sharedTopStaysKeptOut()
{
    Env env(QStringLiteral("i2p-sharedtop"), true);
    I2pBackend be;
    const QString ta = be.makeTorrent(QStringLiteral("Album"), {{QStringLiteral("a.bin"), randomBytes(100000, 21)}, {QStringLiteral("a2.bin"), randomBytes(40000, 22)}}, 32768);
    const QString tb = be.makeTorrent(QStringLiteral("Album"), {{QStringLiteral("b.bin"), randomBytes(100000, 23)}, {QStringLiteral("b2.bin"), randomBytes(40000, 24)}}, 32768);
    env.library->addFolder(env.root + QStringLiteral("/incoming"));
    env.engineUp(&be);
    const QString a = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + ta);
    QTRY_VERIFY(be.active.value(ta).metadata);
    be.active[ta].peerPiecesPerTick = 20;
    QVERIFY(env.waitDone(a, 20000));
    const QString b = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + tb);
    QTRY_VERIFY(be.active.value(tb).metadata);
    be.active[tb].peerPiecesPerTick = 20;
    QVERIFY(env.waitDone(b, 20000));
    const QString top = QDir::cleanPath(env.root + QStringLiteral("/incoming/Album"));
    QCOMPARE(QDir::cleanPath(env.info(a).savePath), top);
    QCOMPARE(QDir::cleanPath(env.info(b).savePath), top);   // one folder for both
    QVERIFY(env.engine->setI2pMode(a, int(I2pMode::Only)));
    QVERIFY(env.engine->setI2pMode(b, int(I2pMode::Only)));
    QVERIFY(env.library->keptOut(top));
    QVERIFY(env.engine->setI2pMode(a, int(I2pMode::Off)));
    QVERIFY2(env.library->keptOut(top), "the folder of a torrent still only over I2P was let go");
    QTest::qWait(300);
    QVERIFY(env.library->unsharedPaths().isEmpty());
    QVERIFY(env.engine->setI2pMode(b, int(I2pMode::Off)));
    QVERIFY(!env.library->keptOut(top));
    QTRY_COMPARE(env.library->unsharedPaths().size(), 1);
}

// [unshared-617] round 2: a torrent only over I2P removed with its files kept: its marks go (its files are greyed rows the
// user may share again); a mark no such torrent has any more at the load (a profile whose torrent left meanwhile) goes too
void TstEngineI2p::removedOnlyLetsItsMarksGo()
{
    Env env(QStringLiteral("i2p-removed"), true);
    I2pBackend be;
    const QString tid = be.makeTorrent(QStringLiteral("e.bin"), {{QStringLiteral("e.bin"), randomBytes(300000, 25)}}, 32768);
    env.library->addFolder(env.root + QStringLiteral("/incoming"));
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + tid);
    QTRY_VERIFY(be.active.value(tid).metadata);
    be.active[tid].peerPiecesPerTick = 20;
    QVERIFY(env.waitDone(id, 20000));
    const QString file = QDir::cleanPath(env.root + QStringLiteral("/incoming/e.bin"));
    env.library->rescan();
    QTRY_COMPARE_WITH_TIMEOUT(env.library->sharedFiles().size(), 1, 20000);
    QVERIFY(env.engine->setI2pMode(id, int(I2pMode::Only)));
    QVERIFY(env.library->keptOut(file));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QTRY_VERIFY(!env.library->keptOut(file));
    QCOMPARE(env.library->excludedPaths(), QStringList{file});   // still unshared
    QTRY_COMPARE(env.library->unsharedPaths().size(), 1);        // a greyed row now
    // a mark of an earlier session that no torrent has: released at the load
    QCOMPARE(env.library->keepOut(file), 1);
    env.engineDown(true);
    env.library->stop(2000);
    env.library.reset();
    env.library = std::make_unique<Library>(&env.settings, env.db.get());
    env.libraryStarted = false;
    env.engineUp(&be);
    QVERIFY(!env.library->keptOut(file));
    QCOMPARE(KvStore(env.db.get()).keys(QStringLiteral("libraryKeptOut")), QStringList());   // nothing stays stored
    QTRY_COMPARE_WITH_TIMEOUT(env.library->unsharedPaths().size(), 1, 20000);
}

// [net-612] a move of its files that runs, or that its session put off (a drop, its names, an add that waits): the torrent
// does not go to the other session meanwhile (the move would be lost there, or run on files that session uses); after the
// move it may
void TstEngineI2p::noSwitchWhileItsFilesMove()
{
    Env env(QStringLiteral("i2p-moving"), true);
    const QByteArray data = randomBytes(300000, 13);
    I2pBackend be;
    const QString tid = be.makeTorrent(QStringLiteral("b.bin"), {{QStringLiteral("b.bin"), data}}, 32768);
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + tid);
    QTRY_VERIFY(be.active.value(tid).metadata);
    QTRY_VERIFY(!env.info(id).savePath.isEmpty());
    const QString to = env.root + QStringLiteral("/elsewhere");
    QVERIFY(env.engine->setDownloadTarget(id, to, QString()));
    QCOMPARE(be.moves, QStringList{QDir::cleanPath(to)});
    QVERIFY(!env.engine->setI2pMode(id, int(I2pMode::Only)));
    QVERIFY(!env.engine->setI2pMode(id, int(I2pMode::Also)));
    QCOMPARE(be.switches, 0);
    QCOMPARE(be.modes.value(tid), I2pMode::Off);
    be.moveDone(tid, QDir::cleanPath(to));
    QTRY_COMPARE(QDir::cleanPath(env.engine->debugInfo(id).value(QStringLiteral("saveDir")).toString()), QDir::cleanPath(to));
    QVERIFY(env.engine->setI2pMode(id, int(I2pMode::Only)));
    QCOMPARE(be.modes.value(tid), I2pMode::Only);
}

// [net-612] Change Destination that the session put off (it carries it out later) and then OctoMX is stopped: the session
// forgot it, the row knows where it was to go. The next start asks for the move again, and the files go there
void TstEngineI2p::moveAskedAgainAfterAStop()
{
    Env env(QStringLiteral("move-put-off"), true);
    const QByteArray data = randomBytes(300000, 14);
    I2pBackend be;
    const QString tid = be.makeTorrent(QStringLiteral("c.bin"), {{QStringLiteral("c.bin"), data}}, 32768);
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + tid);
    QTRY_VERIFY(be.active.value(tid).metadata);
    QTRY_VERIFY(!env.info(id).savePath.isEmpty());
    const QString from = QDir::cleanPath(be.active.value(tid).savePath);
    const QString to = QDir::cleanPath(env.root + QStringLiteral("/elsewhere"));
    QVERIFY(env.engine->setDownloadTarget(id, to, QString()));
    QCOMPARE(be.moves, QStringList{to});
    env.engineDown(true);                                     // the session's put-off move goes with the stop
    be.moves.clear();
    QCOMPARE(QDir::cleanPath(be.active.value(tid).savePath), from);
    env.engineUp(&be);
    QTRY_COMPARE(be.moves, QStringList{to});
    be.moveDone(tid, to);
    QTRY_COMPARE(QDir::cleanPath(env.engine->debugInfo(id).value(QStringLiteral("saveDir")).toString()), to);
    QVERIFY(env.engine->debugInfo(id).value(QStringLiteral("moveError")).toString().isEmpty());
}

QTEST_GUILESS_MAIN(TstEngineI2p)
#include "tst_engine_i2p.moc"
