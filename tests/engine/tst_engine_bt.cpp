// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine: integration with the REAL BitTorrent plugin (libtorrent), offline on 127.0.0.1:
// node A seeds a file; the engine (node B) downloads the same torrent from A AND from a fake HTTP
// mirror at the same time; pieces from the mirror go through reservePieces + injectPiece.
#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <atomic>
#include <QtCore/QScopeGuard>
#include <QtTest/QTest>

#include "core/dao.h"
#include "bt_plugin.h"
#include "core/engine/download.h"
#include "core/library.h"
#include "engine_env.h"
#include "mxhash/ed2k.h"
#include "mx/download_order.h"
#include "mx/file_fate.h"   // [btfix10-618] (8) the drive's identity
#include "mx/trash.h"

using namespace mx;
using namespace mx::etest;

namespace {
struct BtNode {
    SimpleSettings settings;
    std::unique_ptr<NetworkPlugin> plugin;
    TorrentBackend *be = nullptr;
    BitTorrentControl *ctl = nullptr;
    BitTorrentEvents *ev = nullptr;
    QString profile;

    explicit BtNode(const QString &prof, bool limitLan = false) : profile(prof)
    {
        namespace k = keys;
        settings.setValue(QString(k::bt::Dht), false);
        settings.setValue(QString(k::bt::Lsd), false);
        settings.setValue(QString(k::connection::Upnp), false);
        settings.setValue(QString(k::connection::NatPmp), false);
        settings.setValue(QString(k::connection::Ipv6), false);
        settings.setValue(QString(k::connection::BindInterface), QStringLiteral("127.0.0.1"));
        settings.setValue(QString(k::bt::ListenPort), 0);
        settings.setValue(QString(k::bt::ExtraTrackers), QStringList());
        settings.setValue(QString(k::bt::SeedRatioLimit), 0.0);
        settings.setValue(QString(k::bandwidth::LimitLan), limitLan);
        settings.setValue(QStringLiteral("bt/allowMultipleConnectionsPerIp"), true);
        plugin.reset(createBitTorrentPlugin());
        be = dynamic_cast<TorrentBackend *>(plugin.get());
        ctl = dynamic_cast<BitTorrentControl *>(plugin.get());
        ev = qobject_cast<BitTorrentEvents *>(be->torrentEvents());
        PluginContext ctx;
        ctx.settings = &settings;
        ctx.profileDir = profile;
        ctx.dataDir = profile + QStringLiteral("/bt");
        ctx.clientName = QStringLiteral("OctoMX");
        ctx.clientVersion = QStringLiteral(MX_VERSION_STRING);
        plugin->init(ctx);
    }
    bool start()
    {
        plugin->start();
        return QTest::qWaitFor([this] { return plugin->status().listenPort > 0; }, 10000);
    }
    QString endpoint() const { return QStringLiteral("127.0.0.1:%1").arg(plugin->status().listenPort); }
};

void writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
}

// [trk-1] the tracker list as Edit Trackers shows it
QStringList trackersOf(Env &env, const QString &id)
{
    QSignalSpy spy(env.engine.get(), &TransferService::downloadTrackers);
    env.engine->requestTrackers(id);
    // [rare-604] a wait for the answer, as ask() in tst_bt_trackers: the worker answers after the synced writes before it
    // (each up to 1.5 s on a busy machine; with every sync made 500 ms long, 10 s were not enough)
    if (!QTest::qWaitFor([&] { return !spy.isEmpty(); }, 60000)) return {QStringLiteral("no answer")};
    QStringList out;
    for (const Tracker &t : spy.last().at(1).value<TorrentTrackers>().list) out << t.url;
    return out;
}
} // namespace

class TstEngineBt : public QObject {
    Q_OBJECT
private slots:
    void btPlusHttpMirror();
    void httpOnlyInjection();
    void uploadedEverAndInThisSession();
    void promotionWithRealLibtorrent();
    void promotedFileStaysBusy();   // [mine-612]
    void moveTorrentStorage();   // [engine-3]
    void sequentialWithRealLibtorrent();   // [dl-1]
    void firstLastWithRealLibtorrent();    // [dl-1]
    void removeKeepResumeAndDelete();      // [ui-j]
    void verifyAndRestartWithRealLibtorrent();   // [ver-1]
    void editedTrackers();                       // [trk-1]
    void repairOfASharedTorrent();               // [iss-47] round 2
    void revReaddAtOnceWithRealLibtorrent();     // [rev-readd-617]
    void heldSeedSeedsWhenBack();                // [btaway-618] round 3
    void heldSeedDeleteWaitsForItsDrive();       // [btaway-618] round 3
    void heldSeedTakenWhereItIsNow();            // [btaway-618] round 6
    void heldDownloadTakenWhereItIsNow();        // [btaway-618] round 6
    void finishedFileGoneNoFetch();              // [btaway-618] round 6: the general rule, the proof row
    void finishedPieceDamagedNoFetch_data();
    void finishedPieceDamagedNoFetch();          // [btaway-618] round 6: a piece damaged, a normal start; and Verify File
    void sameTorrentAgainNoSecondRow_data();     // [btfix10-618] (8)
    void sameTorrentAgainNoSecondRow();
    void heldTakeDeleteDuringJudge();   // [btaway-618] review r6
    void heldTakeDeleteDuringJudgeZeros();   // [btaway-618] review r6 recheck (the reviewer's row)

private:
    void run(bool withPeer);
    void order(bool sequential);
};

void TstEngineBt::run(bool withPeer)
{
    const QString name = withPeer ? QStringLiteral("bt-mixed") : QStringLiteral("bt-inject");
    Env env(name);
    const QByteArray data = randomBytes(24 * 1024 * 1024 + 4321, withPeer ? 51 : 52);
    const QString src = env.root + QStringLiteral("/seed/payload.bin");
    writeFile(src, data);

    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(src, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !ready.isEmpty(); }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY2(QTest::qWaitFor([&] { return QFile::exists(torrentFile) && QFileInfo(torrentFile).size() > 0; }, 10000), qPrintable(torrentFile));

    BtNode b(env.root + QStringLiteral("/nodeB"), /*limitLan*/ true);
    QVERIFY(b.start());
    if (withPeer) b.ctl->setRateLimits(1536 * 1024, 0);   // slow BitTorrent peer, so the mirror matters
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    SourceConfig mirror;
    mirror.data = data;
    mirror.bytesPerSec = withPeer ? (2 << 20) : (16 << 20);
    mirror.maxPending = 4;
    mirror.pref = 256 * 1024;
    const SearchSource ms = http->addSource(QStringLiteral("https://mirror.example/payload.bin"), mirror);
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};   // before the nodes go away

    DownloadRequest r;
    r.uri = torrentFile;
    r.sources = {ms};
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    if (withPeer) {
        QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(tid).id.isEmpty(); }, 10000));
        b.ctl->addPeer(tid, a.endpoint());
    }
    QVERIFY2(env.waitDone(id, 180000), qPrintable(env.info(id).statusText));
    const QVariantMap dbg = env.engine->debugInfo(id);
    const TorrentSnapshot s = b.be->snapshot(tid);
    const int injected = dbg.value(QStringLiteral("injectedPieces")).toInt();
    qInfo("%s: %d pieces of %d bytes; injected from HTTP: %d pieces (%lld bytes); from BitTorrent: %d pieces; preverify failures %d",
          qPrintable(name), s.numPieces, s.pieceLength, injected, dbg.value(QStringLiteral("injectedBytes")).toLongLong(),
          s.numPieces - injected, dbg.value(QStringLiteral("piecePreverifyFailures")).toInt());
    QCOMPARE(readFile(env.info(id).savePath), data);
    // [up-615] C1: the last write of the torrent's file against the completion the record keeps (a library file written
    // later than the completion plus Download::kCompletedSlackSec is not taken as the torrent's)
    const QDateTime completed = env.engine->downloadObject(id)->record().completed;
    const QDateTime written = QFileInfo(env.info(id).savePath).lastModified();
    qInfo("%s: the file was last written %lld ms after the completion", qPrintable(name), static_cast<long long>(completed.msecsTo(written)));
    QVERIFY(completed.isValid() && written <= completed.addSecs(engine::Download::kCompletedSlackSec));
    QVERIFY(injected > 0);
    if (withPeer) {
        QVERIFY2(injected < s.numPieces, "nothing came from the BitTorrent peer");
        QVERIFY(a.be->snapshot(tid).uploadedBytes > 0);
    } else {
        QCOMPARE(injected, s.numPieces);
    }
}

void TstEngineBt::btPlusHttpMirror() { run(true); }
// [ui-l] what a torrent uploaded: ever (kept over a restart) and since the program started
void TstEngineBt::uploadedEverAndInThisSession()
{
    Env env(QStringLiteral("bt-uploaded"));
    const QByteArray data = randomBytes(3 * 1024 * 1024, 77);
    const QString src = env.root + QStringLiteral("/seed/up.bin");
    writeFile(src, data);
    QString tid;
    qint64 sent = 0;
    {
        BtNode a(env.root + QStringLiteral("/nodeA")), b(env.root + QStringLiteral("/nodeB"));
        QVERIFY(a.start() && b.start());
        QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
        QString err;
        QVERIFY2(a.be->seedLocalFile(src, &err), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return !ready.isEmpty(); }, 60000));
        tid = ready.first().at(1).toString();
        QCOMPARE(a.be->snapshot(tid).uploadedBytes, qint64(0));
        QCOMPARE(b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:") + tid, {}, env.root + QStringLiteral("/got"), false, {}, &err), tid);
        b.ctl->addPeer(tid, a.endpoint());
        QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(tid).finished; }, 60000));
        QVERIFY(QTest::qWaitFor([&] { return a.be->snapshot(tid).uploadedBytes >= data.size(); }, 10000));
        QTest::qWait(1500);   // the last status
        sent = a.be->snapshot(tid).uploadedBytes;
        QCOMPARE(a.be->snapshot(tid).uploadedSession, sent);
        a.plugin->stop();
        b.plugin->stop();
    }
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(QTest::qWaitFor([&] { return a.be->torrents().contains(tid); }, 10000));
    QCOMPARE(a.be->snapshot(tid).uploadedBytes, sent);   // before the network is even started
    QVERIFY(a.start());
    QTest::qWait(2500);
    QCOMPARE(a.be->snapshot(tid).uploadedBytes, sent);
    QCOMPARE(a.be->snapshot(tid).uploadedSession, qint64(0));
}

void TstEngineBt::httpOnlyInjection() { run(false); }

// part-file download (eD2k-like source + part hashes) learns the btih from a hash-link plugin
// mid-way, promotes itself to a real libtorrent torrent and finishes from the BT peer
void TstEngineBt::promotionWithRealLibtorrent()
{
    constexpr qint64 P = hash::Ed2kHasher::PartSize;
    Env env(QStringLiteral("bt-promote"));
    const QByteArray data = randomBytes(3 * P + 777, 53);
    const QString src = env.root + QStringLiteral("/seed/promo.bin");
    writeFile(src, data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(src, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !ready.isEmpty(); }, 60000));
    const QString tid = ready.first().at(1).toString();

    BtNode b(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b.start());
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 3 << 20;
    c.stallAfterBytes = true;            // goes silent after the first part: the BT peer must finish
    c.stallAt = P + 2 * 1024 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://promo"), c, QStringLiteral("30.0.0.1:4662"));
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};

    DownloadRequest r;
    r.name = QStringLiteral("promo.bin");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {s};
    {   // the torrent of this file is a link this program proved itself (its library hashed the file and made the
        // torrent): it may take the download over (checked against a held piece); a torrent only another party named
        // would never run for a download with a chosen file hash
        FileHashes all = r.hashes;
        all.btih = QByteArray::fromHex(tid.toLatin1());
        HashLinksDao(env.db.get()).upsert(all, data.size(), QStringLiteral("promo.bin"), QStringLiteral("library"));
    }
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= P; }, 30000));
    QCOMPARE(env.engine->debugInfo(id).value(QStringLiteral("store")).toString(), QStringLiteral("part"));
    const qint64 verifiedBefore = env.info(id).done;
    QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(tid); }, 10000));
    // [trk-1] the torrent among the sources of a download from several networks has trackers to edit
    const QString tracker = QStringLiteral("udp://127.0.0.1:9/mine");
    QVERIFY(env.engine->canEditTrackers(id));
    QVERIFY(env.engine->editTrackers(id, trackerEdit({}, {Tracker(tracker)})));
    b.ctl->addPeer(tid, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return env.engine->debugInfo(id).value(QStringLiteral("store")).toString() == QLatin1String("torrent"); }, 30000));
    {   // [own-612] the file the promotion moved there is the download's own: a delete takes it, nothing is kept
        const DownloadDiskInfo di = env.engine->diskInfo(id);
        QVERIFY2(di.kept.isEmpty(), qPrintable(di.kept.join(QLatin1Char('|')) + QStringLiteral(" / ") + di.keptWhy));
        QVERIFY2(di.paths.contains(env.info(id).savePath), qPrintable(di.paths.join(QLatin1Char('|')) + QStringLiteral(" / ") + env.info(id).savePath));
    }
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    {
        const DownloadDiskInfo di = env.engine->diskInfo(id);
        QVERIFY2(di.kept.isEmpty() && di.paths.contains(env.info(id).savePath), qPrintable(di.paths.join(QLatin1Char('|'))));
    }
    {
        const QByteArray got = readFile(env.info(id).savePath);
        qint64 diff = -1;
        for (qint64 i = 0; i < qMin(got.size(), data.size()); ++i)
            if (got.at(i) != data.at(i)) { diff = i; break; }
        QVERIFY2(got == data, qPrintable(QStringLiteral("%1 of %2 bytes, first difference at %3").arg(got.size()).arg(data.size()).arg(diff)));
    }
    QTest::qWait(1500);
    const qint64 fromPeer = a.be->snapshot(tid).uploadedBytes;
    const int L = b.be->snapshot(tid).pieceLength;
    qInfo("promoted after %lld verified bytes; BT peer uploaded %lld of %lld bytes; injected %d pieces",
          verifiedBefore, fromPeer, qint64(data.size()), env.engine->debugInfo(id).value(QStringLiteral("injectedPieces")).toInt());
    QVERIFY2(fromPeer > 0, "nothing came from the BitTorrent peer");
    QVERIFY2(fromPeer <= data.size() - verifiedBefore + 4LL * L, "verified data was downloaded again");
    QVERIFY(QFileInfo(env.info(id).savePath).absolutePath() == QFileInfo(env.root + QStringLiteral("/incoming/x")).absolutePath());
    QCOMPARE(trackersOf(env, id), QStringList{tracker});   // [trk-1]
}

// [mine-612] (the review's row) a download of another network promoted to a torrent writes its file in the shared
// incoming folder through libtorrent. Until it completes, the library must not read or offer that file (busy): the
// download was armed for a look at its folder when it was added (every new download is) and never looked, the
// promotion added its torrent itself. A minute of the library's rescan is 6 s here (it finds the file without a push)
void TstEngineBt::promotedFileStaysBusy()
{
    constexpr qint64 P = hash::Ed2kHasher::PartSize;
    const QByteArray minuteWas = qgetenv("MX_TEST_MINUTE_MS");
    qputenv("MX_TEST_MINUTE_MS", "6000");
    struct Minute { QByteArray was; ~Minute() { if (was.isEmpty()) qunsetenv("MX_TEST_MINUTE_MS"); else qputenv("MX_TEST_MINUTE_MS", was); } } minute{minuteWas};
    Env env(QStringLiteral("bt-mine-promote"), true);
    env.settings.setValue(QString(keys::transfers::ShareCompleted), true);
    const QByteArray data = randomBytes(3 * P + 777, 59);
    const QString src = env.root + QStringLiteral("/seed/promo.bin");
    writeFile(src, data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(src, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !ready.isEmpty(); }, 60000));
    const QString tid = ready.first().at(1).toString();
    BtNode b(env.root + QStringLiteral("/nodeB"), true);
    QVERIFY(b.start());
    b.ctl->setRateLimits(1024 * 1024, 0);   // the torrent part takes a while
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 3 << 20;
    c.stallAfterBytes = true;
    c.stallAt = P + 2 * 1024 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://promo"), c, QStringLiteral("30.0.0.1:4662"));
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.name = QStringLiteral("promo.bin");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {s};
    {   // the torrent of this file is a link this program proved itself (its library hashed the file and made the
        // torrent): it may take the download over (checked against a held piece); a torrent only another party named
        // would never run for a download with a chosen file hash
        FileHashes all = r.hashes;
        all.btih = QByteArray::fromHex(tid.toLatin1());
        HashLinksDao(env.db.get()).upsert(all, data.size(), QStringLiteral("promo.bin"), QStringLiteral("library"));
    }
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= P; }, 30000));
    QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(tid); }, 10000));
    b.ctl->addPeer(tid, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return env.engine->debugInfo(id).value(QStringLiteral("store")).toString() == QLatin1String("torrent"); }, 30000));
    Library *lib = env.library.get();
    QString notBusyAt, sharedAt, hashedAt;
    QSignalSpy hashed(lib, &Library::fileHashed);
    QElapsedTimer clock;
    clock.start();
    const QString target = QFileInfo(env.info(id).savePath).absoluteFilePath();
    qInfo("promoted: the torrent writes %s; armed: %s", qPrintable(target),
          qPrintable(env.engine->debugInfo(id).value(QStringLiteral("exist")).toString()));
    // the seed goes away in the middle: the file stays as it is, incomplete (a torrent without peers for a while)
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(tid).totalDone > 2 * P; }, 60000));
    a.be->removeTorrent(tid, false);
    qInfo("the seed left at %lld of %lld bytes", b.be->snapshot(tid).totalDone, qint64(data.size()));
    while (env.info(id).state != TransferState::Completed && clock.elapsed() < 40000) {
        const qint64 done = b.be->snapshot(tid).totalDone;
        if (done < data.size()) {
            if (notBusyAt.isEmpty() && QFileInfo::exists(target) && !lib->isBusy(target))
                notBusyAt = QStringLiteral("%1 ms (%2 of %3 bytes)").arg(clock.elapsed()).arg(done).arg(data.size());
            for (const SharedFile &sf : lib->sharedFiles())
                if (sharedAt.isEmpty() && QFileInfo(sf.path).absoluteFilePath() == target)
                    sharedAt = QStringLiteral("%1 ms (%2 of %3 bytes)").arg(clock.elapsed()).arg(done).arg(data.size());
            for (const QList<QVariant> &h : std::as_const(hashed))
                if (hashedAt.isEmpty() && QFileInfo(h.at(0).value<SharedFile>().path).absoluteFilePath() == target)
                    hashedAt = QStringLiteral("%1 ms (%2 of %3 bytes)").arg(clock.elapsed()).arg(done).arg(data.size());
        }
        QTest::qWait(20);
    }
    qInfo("the incomplete promoted file: not busy at %s; shared at %s; hashed at %s", qPrintable(notBusyAt), qPrintable(sharedAt), qPrintable(hashedAt));
    qInfo("at the end of the look: %s, %lld of %lld bytes", qPrintable(env.info(id).statusText), b.be->snapshot(tid).totalDone, qint64(data.size()));
    QVERIFY2(notBusyAt.isEmpty(), qPrintable(QStringLiteral("the promoted file was not busy while the torrent wrote it: ") + notBusyAt));
    QVERIFY2(sharedAt.isEmpty(), qPrintable(QStringLiteral("the incomplete promoted file was shared: ") + sharedAt));
}

// [engine-3] TransferService::setDownloadTarget on a running torrent: libtorrent move_storage with a
// real session. A target that already holds a file of that name is refused by libtorrent (nothing
// overwritten, the download carries on where it was); a free target moves the data mid-download
// and the torrent completes there.
void TstEngineBt::moveTorrentStorage()
{
    Env env(QStringLiteral("bt-move"));
    const QByteArray data = randomBytes(12 * 1024 * 1024 + 99, 54);
    const QString src = env.root + QStringLiteral("/seed/move.bin");
    writeFile(src, data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(src, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !ready.isEmpty(); }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFile::exists(torrentFile) && QFileInfo(torrentFile).size() > 0; }, 10000));

    BtNode b(env.root + QStringLiteral("/nodeB"), /*limitLan*/ true);
    QVERIFY(b.start());
    b.ctl->setRateLimits(1024 * 1024, 0);   // ~12 s: time to move in the middle
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QSignalSpy moved(b.ev, &TorrentEvents::torrentStorageMoved);
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(tid).id.isEmpty(); }, 10000));
    b.ctl->addPeer(tid, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(tid).totalDone > 2 * 1024 * 1024; }, 30000));

    // 1) the target already has a "move.bin": refused, nothing overwritten
    const QString busy = env.root + QStringLiteral("/busy");
    writeFile(busy + QStringLiteral("/move.bin"), QByteArrayLiteral("keep me"));
    QVERIFY(env.engine->setDownloadTarget(id, busy, QString()));
    QVERIFY(QTest::qWaitFor([&] { return moved.count() == 1; }, 20000));
    QCOMPARE(moved.first().at(2).toBool(), false);
    QCOMPARE(readFile(busy + QStringLiteral("/move.bin")), QByteArrayLiteral("keep me"));
    const QVariantMap d1 = env.engine->debugInfo(id);
    qInfo("refused move: %s", qPrintable(d1.value(QStringLiteral("moveError")).toString()));
    QVERIFY(!d1.value(QStringLiteral("moveError")).toString().isEmpty());
    // a torrent keeps its own file names
    QVERIFY(!env.engine->setDownloadTarget(id, busy, QStringLiteral("other-name.bin")));

    // 2) a free target, mid-download
    const qint64 doneAtMove = b.be->snapshot(tid).totalDone;
    const QString target = env.root + QStringLiteral("/moved here");
    QVERIFY(env.engine->setDownloadTarget(id, target, QString()));
    QVERIFY(QTest::qWaitFor([&] { return moved.count() == 2; }, 30000));
    QCOMPARE(moved.at(1).at(2).toBool(), true);
    QCOMPARE(QDir::cleanPath(moved.at(1).at(1).toString()), QDir::cleanPath(target));
    QCOMPARE(QDir::cleanPath(env.engine->debugInfo(id).value(QStringLiteral("saveDir")).toString()), QDir::cleanPath(target));
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    const QString path = env.info(id).savePath;
    qInfo("moved at %lld of %lld bytes; completed at %s", doneAtMove, qint64(data.size()), qPrintable(path));
    QVERIFY(doneAtMove < data.size());
    QCOMPARE(QDir::cleanPath(QFileInfo(path).absolutePath()), QDir::cleanPath(target));
    QCOMPARE(readFile(path), data);
    QVERIFY(!QFile::exists(env.root + QStringLiteral("/incoming/move.bin")));
    QCOMPARE(b.be->snapshot(tid).savePath.isEmpty() ? target : QDir::cleanPath(b.be->snapshot(tid).savePath), QDir::cleanPath(target));
}

// [dl-1] libtorrent follows the engine's order flags: one peer seeds, node B downloads slowly; the
// engine's block map (debugInfo "heldRanges", complete pieces) shows the order
namespace {
QList<QPair<qint64, qint64>> heldRanges(DownloadEngine *e, const QString &id)
{
    QList<QPair<qint64, qint64>> out;
    for (const QVariant &v : e->debugInfo(id).value(QStringLiteral("heldRanges")).toList())
        out << qMakePair(v.toList().value(0).toLongLong(), v.toList().value(1).toLongLong());
    return out;
}
qint64 covered(const QList<QPair<qint64, qint64>> &r, qint64 s, qint64 e)
{
    qint64 n = 0;
    for (const auto &x : r) n += qMax<qint64>(0, qMin(e, x.second) - qMax(s, x.first));
    return n;
}
} // namespace

void TstEngineBt::order(bool sequential)
{
    const QString name = sequential ? QStringLiteral("bt-seq") : QStringLiteral("bt-fl");
    Env env(name);
    env.settings.setValue(QString(keys::transfers::SequentialDefault), sequential);
    env.settings.setValue(QString(keys::transfers::FirstLastDefault), !sequential);
    // [eng-1] first and last: libtorrent's whole-piece preference (whole_pieces_threshold, 20 s) makes
    // a peer that is fast enough request runs of contiguous pieces, payload rate x 20 s capped at 8 MiB,
    // and the expansion ignores priorities: a band piece near a band edge drags up to 8 MiB of its
    // neighbours along (seen: held 0 to 5.75 and 17.81 to 24 MB when both 4 MiB bands were complete).
    // With 24 MiB the middle (16 MiB) was no larger than that spill on both edges, so whether the middle
    // stayed under its bound was luck (about 1 run in 30 failed, with or without the eng-1 change).
    // 96 MiB keeps the bands at 4 MiB and makes the middle (88 MiB) 5.5 times the largest spill.
    const qint64 size = (sequential ? 24 : 96) * 1024 * 1024;
    const QByteArray data = randomBytes(size, sequential ? 61 : 62);
    const QString src = env.root + QStringLiteral("/seed/clip.mkv");
    writeFile(src, data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(src, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !ready.isEmpty(); }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFile::exists(torrentFile) && QFileInfo(torrentFile).size() > 0; }, 10000));
    BtNode b(env.root + QStringLiteral("/nodeB"), /*limitLan*/ true);
    QVERIFY(b.start());
    b.ctl->setRateLimits((sequential ? 1 : 2) * 1024 * 1024, 0);
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(tid).id.isEmpty(); }, 10000));
    b.ctl->addPeer(tid, a.endpoint());
    const qint64 band = order::headBandBytes(size);   // 4 MiB
    if (sequential) {
        QVERIFY(QTest::qWaitFor([&] { return covered(heldRanges(env.engine.get(), id), 0, size) >= 6 * 1024 * 1024; }, 60000));
        const auto h = heldRanges(env.engine.get(), id);
        const qint64 have = covered(h, 0, size);
        const qint64 L = b.be->snapshot(tid).pieceLength;
        qInfo("libtorrent sequential: %lld bytes in %d ranges, first [%lld, %lld), piece %lld", have, int(h.size()),
              h.value(0).first, h.value(0).second, L);
        QCOMPARE(h.value(0).first, qint64(0));
        // complete pieces form a prefix, up to the pieces libtorrent has in flight. [net-3] The seed's upload
        // slots count peers of this computer now (LAN peers used to be unchoked at once): until the seed's
        // first unchoke round the downloader is choked and may fetch its "allowed fast" pieces (BEP 6, a
        // fixed set chosen by address, anywhere in the file). So: what lies outside the prefix stays small
        QString ranges;
        for (const auto &x : h) ranges += QStringLiteral(" [%1, %2)").arg(x.first).arg(x.second);
        QVERIFY2(have - h.first().second <= 24 * L, qPrintable(QStringLiteral("too much outside the prefix:") + ranges));
    } else {
        // [eng-1] when the order reached libtorrent (bytes already there) and when the bands were done
        QElapsedTimer clock;
        clock.start();
        qint64 orderMs = -1, doneAtOrder = -1, lastSample = -1000;
        QStringList series;   // every second: head / tail / middle MB held
        QVERIFY(QTest::qWaitFor([&] {
            if (orderMs < 0 && env.engine->debugInfo(id).value(QStringLiteral("orderBackend")).toBool()) {
                orderMs = clock.elapsed();
                doneAtOrder = b.be->snapshot(tid).totalDone;
            }
            const auto h = heldRanges(env.engine.get(), id);
            if (clock.elapsed() - lastSample >= 1000) {
                lastSample = clock.elapsed();
                series << QStringLiteral("%1s %2/%3/%4").arg(lastSample / 1000)
                              .arg(covered(h, 0, band) / 1048576.0, 0, 'f', 1).arg(covered(h, size - band, size) / 1048576.0, 0, 'f', 1)
                              .arg(covered(h, band, size - band) / 1048576.0, 0, 'f', 1);
            }
            return covered(h, 0, band) == band && covered(h, size - band, size) == band;
        }, 60000));
        qInfo("head/tail/middle MB: %s", qPrintable(series.join(QStringLiteral("  "))));
        const auto h = heldRanges(env.engine.get(), id);
        const qint64 middle = covered(h, band, size - band);
        QStringList rs;   // where the held ranges are (MB): the spill is contiguous with the bands
        for (const auto &x : h) rs << QStringLiteral("%1-%2").arg(x.first / 1048576.0, 0, 'f', 2).arg(x.second / 1048576.0, 0, 'f', 2);
        qInfo("held ranges MB: %s", qPrintable(rs.join(QLatin1Char(' '))));
        QStringList conns;   // the connections to the seed: transport and bytes received on each
        for (const TransferSource &p : b.be->snapshot(tid).sources) conns << QStringLiteral("%1 %2").arg(p.connection).arg(p.bytes);
        qInfo("libtorrent first and last: head and tail bands complete, middle %lld of %lld bytes; order in force after %lld ms"
              " with %lld bytes done, bands complete after %lld ms; connections: %s",
              middle, size - 2 * band, orderMs, doneAtOrder, clock.elapsed(), qPrintable(conns.join(QStringLiteral(", "))));
        // libtorrent's picker honours the priorities but still fetches some other pieces (allowed-fast
        // pieces of a choking seed, partial pieces, the contiguous expansion above, at most 8 MiB per
        // picked run): the bands are complete well before the middle. Without the order the bands would
        // complete only near the end, with almost all of the middle there.
        QVERIFY2(middle <= (size - 2 * band) * 4 / 10, "the middle came before the head and tail bands");
    }
    QVERIFY(env.engine->debugInfo(id).value(QStringLiteral("orderBackend")).toBool());
    env.engine->cancel(id, true);
}

void TstEngineBt::sequentialWithRealLibtorrent() { order(true); }
void TstEngineBt::firstLastWithRealLibtorrent() { order(false); }

// [ui-j] removing a torrent download with the real libtorrent: "keep the file" leaves the data in
// the incoming folder and the same torrent continues from it (libtorrent checks what it finds);
// "delete the file" deletes the data for good ([del-611] nothing goes to the trash seam) once libtorrent let it go, and
// the resume data in the profile goes too.
void TstEngineBt::removeKeepResumeAndDelete()
{
    Env env(QStringLiteral("bt-remove"));
    const QString osRoot = env.root + QStringLiteral("/os-root");
    const QByteArray savedRoot = qgetenv("MX_OS_ROOT");
    qputenv("MX_OS_ROOT", osRoot.toUtf8());
    qunsetenv("MX_TRASH");
    struct Restore { QByteArray v; ~Restore() { if (v.isNull()) qunsetenv("MX_OS_ROOT"); else qputenv("MX_OS_ROOT", v); } } restore{savedRoot};
    QVERIFY(trash::redirected() && trash::seamDir().startsWith(env.root));
    const QByteArray data = randomBytes(24 * 1024 * 1024 + 77, 61), data2 = randomBytes(6 * 1024 * 1024 + 5, 62);
    writeFile(env.root + QStringLiteral("/seed/keep.bin"), data);
    writeFile(env.root + QStringLiteral("/seed/gone.bin"), data2);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/keep.bin"), &err), qPrintable(err));
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/gone.bin"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 2; }, 60000));
    QString tid, tid2;
    for (const QList<QVariant> &r : ready)
        (r.at(0).toString().endsWith(QStringLiteral("keep.bin")) ? tid : tid2) = r.at(1).toString();
    auto torrentOf = [&](const QString &id) { return env.root + QStringLiteral("/nodeA/bt/torrents/") + id + QStringLiteral(".torrent"); };
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentOf(tid)).size() > 0 && QFileInfo(torrentOf(tid2)).size() > 0; }, 10000));

    BtNode b(env.root + QStringLiteral("/nodeB"), /*limitLan*/ true);
    QVERIFY(b.start());
    b.ctl->setRateLimits(512 * 1024, 0);   // ~48 s for the first file: time to remove it in the middle
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString in = env.engine->incomingDir();
    const QString persisted = env.root + QStringLiteral("/nodeB/bt/torrents/");

    // ---- keep, then the same torrent again
    DownloadRequest r;
    r.uri = torrentOf(tid);
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(tid).id.isEmpty(); }, 10000));
    b.ctl->addPeer(tid, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(tid).totalDone > 2 * 1024 * 1024; }, 60000));
    const DownloadDiskInfo di = env.engine->diskInfo(id);
    QCOMPARE(di.paths, QStringList{in + QStringLiteral("/keep.bin")});
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->torrents().contains(tid); }, 15000));
    QVERIFY(QFile::exists(in + QStringLiteral("/keep.bin")));
    QCOMPARE(env.engine->keptDownloads().size(), 1);
    const qint64 had = env.engine->keptDownloads().first().done;
    qInfo("kept %lld of %lld bytes", had, qint64(data.size()));
    QVERIFY(had >= 1024 * 1024 && had < data.size());
    b.ctl->setRateLimits(0, 0);
    const QString again = env.engine->download(r);
    QCOMPARE(again, id);
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(tid).hasMetadata; }, 20000));
    // libtorrent checked the data it found: what was kept counts before any peer sent anything
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(tid).totalDone >= had - 512 * 1024; }, 30000));
    qInfo("after the check: %lld bytes", b.be->snapshot(tid).totalDone);
    b.ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(again, 120000), qPrintable(env.info(again).statusText));
    QCOMPARE(readFile(in + QStringLiteral("/keep.bin")), data);

    // ---- delete: the data for good, the resume data out of the profile, nothing else touched
    writeFile(in + QStringLiteral("/someone else.txt"), "not ours");
    b.ctl->setRateLimits(512 * 1024, 0);
    DownloadRequest r2;
    r2.uri = torrentOf(tid2);
    const QString id2 = env.engine->download(r2);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(tid2).id.isEmpty(); }, 10000));
    b.ctl->addPeer(tid2, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(tid2).totalDone > 1024 * 1024; }, 60000));
    QVERIFY(QTest::qWaitFor([&] { return QFile::exists(persisted + tid2 + QStringLiteral(".fastresume")); }, 15000));
    QSignalSpy deleted(env.engine.get(), &TransferService::downloadFilesDeleted);
    env.engine->removeDownload(id2, FileRemoval::Delete);
    QVERIFY(QTest::qWaitFor([&] { return deleted.count() == 1; }, 20000));
    QCOMPARE(deleted.first().at(3).toStringList(), QStringList{in + QStringLiteral("/gone.bin")});
    QVERIFY(!QFile::exists(in + QStringLiteral("/gone.bin")));
    QVERIFY(!QFile::exists(osRoot + QStringLiteral("/trash/files/gone.bin")));
    for (const char *ext : {".fastresume", ".torrent", ".json"})
        QVERIFY2(!QFile::exists(persisted + tid2 + QLatin1String(ext)), ext);
    QTest::qWait(1500);   // nothing comes back once libtorrent's disk thread is done
    QVERIFY(!QFile::exists(in + QStringLiteral("/gone.bin")));
    QCOMPARE(readFile(in + QStringLiteral("/someone else.txt")), QByteArray("not ours"));
    QCOMPARE(readFile(in + QStringLiteral("/keep.bin")), data);
}

// [ver-1] Verify File and Restart Download with real libtorrent on 127.0.0.1: a damaged piece of the
// finished file is found by libtorrent's recheck and only it comes from the seed again; a paused
// download is checked and stays paused (nothing fetched) until it is resumed; Restart Download puts
// the old file in the trash and fetches every piece again with the same metadata
void TstEngineBt::verifyAndRestartWithRealLibtorrent()
{
    Env env(QStringLiteral("bt-verify"));
    const QString osRoot = env.root + QStringLiteral("/os-root");
    const QByteArray savedRoot = qgetenv("MX_OS_ROOT");
    qputenv("MX_OS_ROOT", osRoot.toUtf8());
    qunsetenv("MX_TRASH");
    struct Restore { QByteArray v; ~Restore() { if (v.isNull()) qunsetenv("MX_OS_ROOT"); else qputenv("MX_OS_ROOT", v); } } restore{savedRoot};
    QVERIFY(trash::redirected() && trash::seamDir().startsWith(env.root));
    const QByteArray data = randomBytes(8 * 1024 * 1024 + 4321, 71);
    writeFile(env.root + QStringLiteral("/seed/Lantern.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Lantern.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    BtNode b(env.root + QStringLiteral("/nodeB"), /*limitLan*/ true);
    QVERIFY(b.start());
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(tid).id.isEmpty(); }, 10000));
    b.ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    const QString path = env.engine->incomingDir() + QStringLiteral("/Lantern.mkv");
    QCOMPARE(readFile(path), data);
    const qint64 pl = b.be->snapshot(tid).pieceLength;
    QVERIFY(pl > 0);
    // what the seed sent: its counter is refreshed with its status updates; wait until it shows at
    // least `atLeast`, then until it stays the same for two seconds
    auto uploaded = [&](qint64 atLeast) {
        (void)QTest::qWaitFor([&] { return a.be->snapshot(tid).uploadedBytes >= atLeast; }, 30000);
        qint64 now = a.be->snapshot(tid).uploadedBytes, last = -1;
        for (int i = 0; i < 15 && now != last; ++i) {
            QTest::qWait(2000);
            last = now;
            now = a.be->snapshot(tid).uploadedBytes;
        }
        return now;
    };
    // a seed does not keep a connection to another seed: the peer is named again while waiting
    auto doneWithSeed = [&] {
        int n = 0;
        return QTest::qWaitFor([&] {
            if (n++ % 40 == 0) {
                b.ctl->addPeer(tid, a.endpoint());
            }
            return env.info(id).state == TransferState::Completed;
        }, 120000);
    };
    const qint64 sent0 = uploaded(data.size());
    QVERIFY(sent0 >= data.size());

    // ---- a finished file with one damaged piece
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(5 * pl + 33));
        f.write("XYZ");
    }
    // the damaged piece arrives slowly until the result is read: on a slow machine it was fetched again
    // before that, and the result (taken from the pieces held at that moment) then said "intact". (The seed
    // was paused here before: a connection tried then is refused, and libtorrent tries again after two
    // minutes, longer than this test waits)
    b.ctl->setRateLimits(1024, 0);
    QVERIFY(env.engine->verifyDownload(id));
    QVERIFY(QTest::qWaitFor([&] { return !notices.isEmpty(); }, 60000));
    QString text = notices.last().at(1).toString();
    b.ctl->setRateLimits(0, 0);
    QVERIFY2(text.contains(QStringLiteral("1 piece of 'Lantern.mkv'")) && text.contains(QStringLiteral("being downloaded again")), qPrintable(text));
    QVERIFY2(doneWithSeed(), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(path), data);
    const qint64 sent1 = uploaded(sent0 + pl);
    qInfo("the seed sent %lld bytes again (piece length %lld)", sent1 - sent0, pl);
    QVERIFY2(sent1 - sent0 >= pl && sent1 - sent0 <= 2 * pl, qPrintable(QString::number(sent1 - sent0)));   // that piece, not the file

    // ---- Restart Download: the file deleted for good, every piece again (same metadata, no magnet fetch)
    b.ctl->setRateLimits(400 * 1024, 0);   // slow enough to pause it in the middle below
    notices.clear();
    QVERIFY(env.engine->restartDownload(id));
    QVERIFY(QTest::qWaitFor([&] { return !notices.isEmpty(); }, 20000));
    QVERIFY2(notices.last().at(1).toString().contains(QStringLiteral("starts again from zero")), qPrintable(notices.last().at(1).toString()));
    QVERIFY2(notices.last().at(1).toString().contains(QStringLiteral("deleted for good")), qPrintable(notices.last().at(1).toString()));
    QVERIFY(!QFile::exists(osRoot + QStringLiteral("/trash/files/Lantern.mkv")));   // [del-611]
    // the backend's figures show the restart once its status after the recheck arrived
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(tid).totalDone < 2 * 1024 * 1024; }, 20000));
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 40 == 0) b.ctl->addPeer(tid, a.endpoint());
        return b.be->snapshot(tid).totalDone > 2 * 1024 * 1024;
    }, 60000));

    // ---- a paused download is checked and stays paused: the damaged piece is missing, nothing comes
    env.engine->pause(id);
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(tid).paused; }, 10000));
    int had = -1;   // a piece it has
    for (int p = 0; p < b.be->snapshot(tid).have.size() && had < 0; ++p)
        if (b.be->snapshot(tid).have.testBit(p)) had = p;
    QVERIFY(had >= 0);
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(had * pl + 100));
        f.write("XYZ");
    }
    notices.clear();
    QVERIFY(env.engine->verifyDownload(id));
    QVERIFY(QTest::qWaitFor([&] { return !notices.isEmpty(); }, 60000));
    text = notices.last().at(1).toString();
    QVERIFY2(text.contains(QStringLiteral("1 piece of 'Lantern.mkv'")) && text.contains(QStringLiteral("when you resume it")), qPrintable(text));
    QCOMPARE(env.info(id).state, TransferState::Paused);
    QTest::qWait(2500);
    const TorrentSnapshot sn = b.be->snapshot(tid);
    QVERIFY(sn.paused);
    QVERIFY(!sn.have.testBit(had));
    const qint64 doneWhilePaused = sn.totalDone;
    QTest::qWait(2000);
    QCOMPARE(b.be->snapshot(tid).totalDone, doneWhilePaused);   // nothing fetched while paused
    b.ctl->setRateLimits(0, 0);
    env.engine->resume(id);
    QVERIFY2(doneWithSeed(), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(path), data);
    const qint64 sent2 = uploaded(sent1 + data.size());
    qInfo("the seed sent %lld bytes for the restart", sent2 - sent1);
    QVERIFY(sent2 - sent1 >= qint64(data.size()));   // every byte again
}

// [iss-47] round 2 (audit, the "no longer shared" of issue 50): a finished torrent whose file lies in Shared Files and is
// found damaged by Verify File downloads the damaged piece again. While it does, the file is busy and leaves the
// library's list, and the BitTorrent worker took that for "no longer shared" and paused the torrent: the repair could
// never end, and the file never came back to the list that would have let it run again. Here the library's list
// reaches the plugin as in OctoMX (RealCore).
void TstEngineBt::repairOfASharedTorrent()
{
    Env env(QStringLiteral("bt-repair-shared"), true);
    env.settings.setValue(QString(keys::transfers::ShareCompleted), true);
    const QByteArray data = randomBytes(6 * 1024 * 1024 + 99, 4747);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 07.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 07.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    BtNode b(env.root + QStringLiteral("/nodeB"), /*limitLan*/ true);
    QVERIFY(b.start());
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QObject wire;
    QObject::connect(env.library.get(), &Library::sharedFilesUpdated, &wire, [&](const QList<SharedFile> &f) { b.plugin->setSharedFiles(f); });
    b.plugin->setSharedFiles(env.library->sharedFiles());
    QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(tid).id.isEmpty(); }, 10000));
    b.ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    const QString path = env.engine->incomingDir() + QStringLiteral("/Sample Show 07.mkv");
    SharedFile sf;
    QVERIFY(QTest::qWaitFor([&] { return env.library->sharedFileAt(path, &sf) && sf.hashed; }, 30000));
    QTest::qWait(4000);   // the list with it reached the plugin (pushed at most every 2 s), its worker noted it as shared
    QCOMPARE(env.info(id).sharing, 1);
    const qint64 pl = b.be->snapshot(tid).pieceLength;

    // ---- one damaged piece, found by Verify File: it is fetched again and the torrent seeds on
    {
        const QDateTime mtime = QFileInfo(path).lastModified();
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(3 * pl + 21));
        f.write("XYZ");
        f.setFileTime(mtime, QFileDevice::FileModificationTime);   // the library has no reason to read it again
    }
    // the damaged piece comes slowly until the file has left the list (the worker hears that at once)
    b.ctl->setRateLimits(1024, 0);
    QVERIFY(env.engine->verifyDownload(id));
    QVERIFY(QTest::qWaitFor([&] { return !notices.isEmpty(); }, 60000));
    const QString text = notices.last().at(1).toString();
    QVERIFY2(text.contains(QStringLiteral("being downloaded again")), qPrintable(text));
    QVERIFY(QTest::qWaitFor([&] { return !env.library->sharedFileAt(path, nullptr); }, 10000));   // busy: out of the list
    QTest::qWait(3000);
    b.ctl->setRateLimits(0, 0);
    int n = 0;
    const bool repaired = QTest::qWaitFor([&] {
        if (n++ % 40 == 0) b.ctl->addPeer(tid, a.endpoint());
        return env.info(id).state == TransferState::Completed;
    }, 60000);
    const TorrentSnapshot sn = b.be->snapshot(tid);
    qInfo("after the repair began: row \"%s\"; torrent \"%s\", paused %d, %lld of %lld bytes", qPrintable(env.info(id).statusText),
          qPrintable(sn.statusText), int(sn.paused), sn.totalDone, sn.totalSize);
    QVERIFY2(repaired, "the repair of a shared file never ended");
    QCOMPARE(readFile(path), data);
    // shared again once hashed, and it seeds
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).sharing == 1 && !b.be->snapshot(tid).paused; }, 30000),
             qPrintable(env.info(id).statusText + QStringLiteral(" / ") + b.be->snapshot(tid).statusText));

    QVERIFY(QTest::qWaitFor([&] { return env.library->sharedFileAt(path, &sf) && sf.hashed; }, 30000));   // hashed after the repair
    QTest::qWait(4000);   // that list reached the plugin

    // ---- its time stamp changes: the library reads it again, it is out of the list meanwhile ("no longer shared",
    // the torrent stops), and when it is back the torrent seeds again by itself
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(QDateTime::currentDateTime().addSecs(-7200), QFileDevice::FileModificationTime));
    }
    env.settings.setValue(QString(keys::library::HashLimit), 1);   // 1 MB/s: 6 s, as a large file takes long
    env.library->rescan();
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).statusText.contains(QStringLiteral("not seeding: no longer shared")); }, 30000),
             qPrintable(env.info(id).statusText));
    QElapsedTimer away;
    away.start();
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).sharing == 1 && env.info(id).statusText == QStringLiteral("Complete, seeding") && !b.be->snapshot(tid).paused; }, 60000),
             qPrintable(env.info(id).statusText + QStringLiteral(" / ") + b.be->snapshot(tid).statusText));
    qInfo("read again after a new time stamp: \"no longer shared\" for %lld ms, then it seeds again by itself", away.elapsed());
}

// [trk-1] a changed tracker list holds for a download that has not started yet, over Restart Download
// and over a restart of the program
void TstEngineBt::editedTrackers()
{
    Env env(QStringLiteral("bt-trackers"));
    env.settings.setValue(QString(keys::transfers::MaxDownloads), 1);
    const QString t1 = QStringLiteral("udp://127.0.0.1:9/one"), t2 = QStringLiteral("udp://127.0.0.1:9/two"), t3 = QStringLiteral("udp://127.0.0.1:9/three");
    const QString first(40, QLatin1Char('a')), second(40, QLatin1Char('b'));
    auto link = [&](const QString &btih) { return QStringLiteral("magnet:?xt=urn:btih:%1&dn=Big+Buck+Bunny&tr=%2&tr=%3").arg(btih, t1, t2); };
    auto edit = [&](const QString &id, const QStringList &list) {
        QSignalSpy spy(env.engine.get(), &TransferService::downloadTrackers);
        env.engine->requestTrackers(id);
        if (!QTest::qWaitFor([&] { return !spy.isEmpty(); }, 60000)) return false;   // [rare-604] see trackersOf()
        QList<Tracker> l;
        for (const QString &u : list) l << Tracker(u);
        return env.engine->editTrackers(id, trackerEdit(spy.last().at(1).value<TorrentTrackers>(), l));
    };
    BtNode b(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b.start());
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = link(first);
    const QString id = env.engine->download(r);
    r.uri = link(second);
    const QString queued = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(first); }, 10000));
    QVERIFY(!b.be->torrents().contains(second));
    QCOMPARE(trackersOf(env, queued), (QStringList{t1, t2}));
    QVERIFY(edit(queued, {t2, t3}));
    QCOMPARE(trackersOf(env, queued), (QStringList{t2, t3}));

    QVERIFY(edit(id, {t3}));
    QCOMPARE(trackersOf(env, id), QStringList{t3});
    // [rare-604] the restarted torrent, not the old one that is still leaving: it left (torrentRemoved) and is in the session
    // again (torrentAdded: libtorrent has it, after the synced writes of its record). Asked before, the answer waits for it
    QSignalSpy left(b.ev, &TorrentEvents::torrentRemoved), back(b.ev, &TorrentEvents::torrentAdded);
    QVERIFY(env.engine->restartDownload(id));
    QVERIFY(QTest::qWaitFor([&] { return left.contains(QVariantList{first}) && back.contains(QVariantList{first}); }, 60000));
    QCOMPARE(trackersOf(env, id), QStringList{t3});

    env.engineDown(false);
    env.engineUp(b.be, b.plugin.get());
    QCOMPARE(trackersOf(env, id), QStringList{t3});
    QCOMPARE(trackersOf(env, queued), (QStringList{t2, t3}));
    env.engine->pause(id);
    QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(second); }, 10000));   // its turn
    QCOMPARE(trackersOf(env, queued), (QStringList{t2, t3}));
}

// [rev-readd-617] a finished torrent download removed and added again at once (the same torrent, the same folder; the
// engine reuses the download's id), with the real libtorrent: the plugin's worker holds the new add until libtorrent
// has let the removed one go, and the engine then hears of the removal (torrentGone: the pending delete, torrentReAdd).
// "Keep the file": the new download takes the file as it is (no peer). "Delete the file": whatever the delete rules
// decide, the download added again ends complete with the right content and nothing of it goes afterwards
void TstEngineBt::revReaddAtOnceWithRealLibtorrent()
{
    Env env(QStringLiteral("bt-readd"));
    const QString osRoot = env.root + QStringLiteral("/os-root");
    const QByteArray savedRoot = qgetenv("MX_OS_ROOT");
    qputenv("MX_OS_ROOT", osRoot.toUtf8());
    qunsetenv("MX_TRASH");
    struct Restore { QByteArray v; ~Restore() { if (v.isNull()) qunsetenv("MX_OS_ROOT"); else qputenv("MX_OS_ROOT", v); } } restore{savedRoot};
    QVERIFY(trash::redirected() && trash::seamDir().startsWith(env.root));
    const QByteArray data = randomBytes(6 * 1024 * 1024 + 91, 91);
    writeFile(env.root + QStringLiteral("/seed/Readd Sample.bin"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Readd Sample.bin"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    BtNode b(env.root + QStringLiteral("/nodeB"), /*limitLan*/ true);
    QVERIFY(b.start());
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QSignalSpy removedEv(b.ev, &TorrentEvents::torrentRemoved);
    QSignalSpy deleted(env.engine.get(), &TransferService::downloadFilesDeleted);
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(tid).id.isEmpty(); }, 10000));
    b.ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    const QString path = env.engine->incomingDir() + QStringLiteral("/Readd Sample.bin");
    QCOMPARE(readFile(path), data);

    // ---- keep the file, the same torrent again at once: from the file alone
    env.engine->removeDownload(id, FileRemoval::Keep);
    const QString again = env.engine->download(r);
    QVERIFY(!again.isEmpty());
    QVERIFY2(env.waitDone(again, 120000), qPrintable(env.info(again).statusText));
    QVERIFY(QTest::qWaitFor([&] { return removedEv.count() >= 1; }, 30000));
    QCOMPARE(readFile(path), data);
    QVERIFY(b.be->torrents().contains(tid));
    QTest::qWait(1500);
    QCOMPARE(removedEv.count(), 1);
    QVERIFY(b.be->torrents().contains(tid));
    QCOMPARE(env.info(again).state, TransferState::Completed);

    // ---- delete the file, the same torrent again at once
    env.engine->removeDownload(again, FileRemoval::Delete);
    const QString third = env.engine->download(r);
    QVERIFY(!third.isEmpty());
    int n = 0;
    QVERIFY2(QTest::qWaitFor([&] {
        if (n++ % 40 == 0 && !b.be->snapshot(tid).id.isEmpty()) b.ctl->addPeer(tid, a.endpoint());
        return env.info(third).state == TransferState::Completed;
    }, 120000), qPrintable(env.info(third).statusText));
    QVERIFY(QTest::qWaitFor([&] { return removedEv.count() >= 2; }, 30000));
    QTest::qWait(env.tuning.removeFallbackMs + 3000);   // a delete that waited for the fallback has run by now
    qInfo("deletes reported: %d; removals told: %d", int(deleted.count()), int(removedEv.count()));
    for (const QList<QVariant> &d : std::as_const(deleted)) qInfo() << "deleted:" << d.at(3).toStringList();
    QVERIFY2(QFile::exists(path), "the file of the download added again went");
    QCOMPARE(readFile(path), data);
    QCOMPARE(env.info(third).state, TransferState::Completed);
    QVERIFY(b.be->torrents().contains(tid));
    QCOMPARE(b.be->snapshot(tid).have.count(true), b.be->snapshot(tid).numPieces);
    QCOMPARE(removedEv.count(), 2);
}

QTEST_GUILESS_MAIN(TstEngineBt)
// [btaway-618] round 3 (review): a finished torrent download whose folder is away at a start is held by the worker; when
// its folder is back it seeds (the engine does not pause it: a finished row is never "active"), the resume data written
// then says so, and at the next start it seeds again
void TstEngineBt::heldSeedSeedsWhenBack()
{
    Env env(QStringLiteral("bt-held-seed"));
    const QByteArray data = randomBytes(3 * 1024 * 1024 + 77, 6180);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 09.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 09.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    auto b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};   // before the node goes away (idempotent)
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).paused; }, 10000));
    const QString inc = env.engine->incomingDir();
    const auto restart = [&] {
        env.engineDown(true);
        b.reset();
        b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
        return b->start();
    };
    env.engineDown(true);
    b.reset();
    const QString away = env.root + QStringLiteral("/incoming-away");
    QVERIFY(QDir().rename(inc, away));   // its drive is away at the start
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QVERIFY2(QTest::qWaitFor([&] { return !b->be->snapshot(tid).folderWaiting.isEmpty(); }, 10000), "not held");
    QTest::qWait(1500);
    qInfo("held: %s", qPrintable(QString(env.info(id).statusText)));   // a finished row: its status stays (it is not running)
    QVERIFY(QDir().rename(away, inc));
    QVERIFY2(QTest::qWaitFor([&] { return b->be->snapshot(tid).folderWaiting.isEmpty() && b->be->snapshot(tid).finished; }, 40000), "not back");
    QTest::qWait(3000);   // the engine has heard of it (and would have paused it)
    qInfo("back: paused %d, %s", int(b->be->snapshot(tid).paused), qPrintable(QString(env.info(id).statusText)));
    QVERIFY2(!b->be->snapshot(tid).paused, "a finished torrent is paused when its folder is back");
    QVERIFY(restart());   // its resume data written at the close
    env.engineUp(b->be, b->plugin.get());
    QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(tid).finished; }, 20000));
    QTest::qWait(3000);
    qInfo("the next start: paused %d, %s", int(b->be->snapshot(tid).paused), qPrintable(QString(env.info(id).statusText)));
    QVERIFY2(!b->be->snapshot(tid).paused, "it does not seed at the next start");
    QVERIFY(env.info(id).state == TransferState::Completed);
    env.engineDown(true);
}

// [btaway-618] round 3: Remove with Delete Files of a finished torrent held at a start because the drive of its folder is
// away (its row has no torrent store: the delete learns the hold and the noted drive from the snapshot): nothing is
// deleted, the user is told, the delete waits; the next start with the drive there deletes its file. (A drive away is a
// folder whose parent cannot be looked into here)
void TstEngineBt::heldSeedDeleteWaitsForItsDrive()
{
#ifdef Q_OS_WIN
    QSKIP("a folder that cannot be looked into is made with POSIX permissions");
#else
    Env env(QStringLiteral("bt-held-del"));
    const QString mnt = env.root + QStringLiteral("/mnt");
    const QString drive = mnt + QStringLiteral("/drive");
    env.settings.setValue(QString(keys::transfers::IncomingDir), drive + QStringLiteral("/incoming"));
    const QByteArray data = randomBytes(2 * 1024 * 1024 + 99, 6181);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 10.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 10.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    auto b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    const QString file = env.info(id).savePath;
    QVERIFY(file.startsWith(drive + QLatin1Char('/')));
    QTest::qWait(1500);   // its drive noted (the worker's tick)
    env.engineDown(true);
    b.reset();
    const QString away = env.root + QStringLiteral("/drive-away");
    const QString fileAway = away + file.mid(drive.size());
    const auto openMnt = [&] { QFile::setPermissions(mnt, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner); };
    const auto restore = qScopeGuard(openMnt);
    QVERIFY(QDir().rename(drive, away));
    QVERIFY(QFile::setPermissions(mnt, QFileDevice::WriteOwner | QFileDevice::ExeOwner));   // cannot be looked into
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QVERIFY2(QTest::qWaitFor([&] { return !b->be->snapshot(tid).folderWaiting.isEmpty(); }, 10000), "not held");
    QVERIFY2(!b->be->snapshot(tid).folderDrive.isEmpty(), "no drive noted");
    QSignalSpy told(env.engine.get(), &TransferService::downloadFilesDeleted);
    env.engine->removeDownload(id, FileRemoval::Delete);
    QVERIFY(QTest::qWaitFor([&] { return !told.isEmpty(); }, 15000));
    const QString why = told.first().at(5).toStringList().join(QLatin1Char('\n'));
    qInfo("told: %s", qPrintable(why));
    QVERIFY2(why.contains(QStringLiteral("its drive is not connected")), qPrintable(why));
    QVERIFY(told.first().at(3).toStringList().isEmpty());
    env.engineDown(true);
    b.reset();
    QVERIFY(QFileInfo::exists(fileAway));
    openMnt();
    QVERIFY(QDir().rename(away, drive));
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QVERIFY2(QTest::qWaitFor([&] { return !QFileInfo::exists(file); }, 20000), "its file stayed once its drive was back");
    env.engineDown(true);
#endif
}

// [btfix10-618] (8) the same .torrent opened again (a copy of it, as the user's second start of the program with it on its
// command line or Add Torrent does: the window's path, askFiles) while its finished row is whole and seeds, held for a file
// that is gone (T4), kept as changed, or held for its folder: no second row of the torrent; the request is the row that is
// here (its id), and the window's question ("here already") knows it when the row is finished and whole
void TstEngineBt::sameTorrentAgainNoSecondRow_data()
{
    QTest::addColumn<QString>("state");
    for (const char *k : {"whole", "gone", "kept", "held", "kept, Verify File"}) QTest::newRow(k) << QString::fromLatin1(k);
}

void TstEngineBt::sameTorrentAgainNoSecondRow()
{
    QFETCH(QString, state);
    // "kept, Verify File": (2a) the Status tip of the kept row says why; (6) Verify File's repair shows the status of a row
    // that runs, never "its files are not all in its folder" (the file is there)
    const bool verifyRow = state.startsWith(QLatin1String("kept, "));
    if (verifyRow) state = QStringLiteral("kept");
    Env env(QStringLiteral("bt-again-") + state + (verifyRow ? QStringLiteral("-v") : QString()));
    const QByteArray data = randomBytes(2 * 1024 * 1024 + 501, 6301);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 31.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 31.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    auto b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    const QString file = env.info(id).savePath;
    const QString recordFile = env.root + QStringLiteral("/nodeB/bt/torrents/") + tid + QStringLiteral(".json");
    const auto recordHas = [&](const char *key) {
        QFile rf(recordFile);
        return rf.open(QIODevice::ReadOnly) && rf.readAll().contains(key);
    };
    QVERIFY2(QTest::qWaitFor([&] { return recordHas("\"origins\"") && recordHas("\"dataDrive\""); }, 20000), "the file's origin was not noted");
    QTest::qWait(1500);
    const auto status = [&] { return QString(env.info(id).statusText); };
    if (state != QLatin1String("whole")) {
        env.engineDown(true);
        b.reset();
        if (state == QLatin1String("gone")) {
            QVERIFY(QFile::remove(file));
        } else {   // the user's bytes in the middle of it, the size stays
            QFile f(file);
            QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(1024 * 1024 + 100));
            QCOMPARE(f.write(QByteArray(4096, 'u')), qint64(4096));
        }
        if (state == QLatin1String("held")) {   // and the drive noted for its data is another one: held, its files not proven
            QFile rf(recordFile);
            QVERIFY(rf.open(QIODevice::ReadOnly));
            QVariantMap m = QJsonDocument::fromJson(rf.readAll()).object().toVariantMap();
            rf.close();
            const QString noted = m.value(QStringLiteral("dataDrive")).toString();
            const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
            if (kind.isEmpty()) QSKIP("no identity read for this drive here");
            m.insert(QStringLiteral("dataDrive"), mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e"));
            QVERIFY(rf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            rf.write(QJsonDocument(QJsonObject::fromVariantMap(m)).toJson());
        }
        b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
        QVERIFY(b->start());
        env.engineUp(b->be, b->plugin.get());
        const QString want = state == QLatin1String("gone") ? QStringLiteral("not all in its folder")
                             : state == QLatin1String("kept") ? QStringLiteral("a file was changed")
                                                              : QStringLiteral("Waiting: its files are not confirmed");   // (5) B
        QVERIFY2(QTest::qWaitFor([&] { return status().contains(want); }, 40000), qPrintable(status()));
    }
    // the same torrent again: a copy of the .torrent elsewhere, through the window's path
    const QString copy = env.root + QStringLiteral("/Downloads/Sample Show 31 (copy).torrent");
    QVERIFY(QDir().mkpath(QFileInfo(copy).absolutePath()));
    QVERIFY(QFile::copy(torrentFile, copy));
    const int rows = env.engine->downloads().size();
    DownloadRequest again;
    again.uri = copy;
    again.askFiles = true;
    const QList<HereFile> here = env.engine->hereFor(again);
    QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
    const QString got = env.engine->download(again);
    QTest::qWait(4000);
    qInfo("%s: the request gave %s (row %s), %d rows (%d before), here %d; row: %s", qPrintable(state), qPrintable(got), qPrintable(id),
          int(env.engine->downloads().size()), rows, int(here.size()), qPrintable(status()));
    QCOMPARE(env.engine->downloads().size(), rows);   // no second row
    QCOMPARE(got, id);
    if (state == QLatin1String("whole")) QVERIFY2(!here.isEmpty() && here.first().rowId == id, "the window does not know it is here");
    if (state != QLatin1String("whole")) QVERIFY2(here.isEmpty(), "the window says \"you already have this file\"");   // [btfix11-618]
    if (state == QLatin1String("kept")) {
        bool told = false;
        for (const QList<QVariant> &n : std::as_const(notices))
            told = told || (n.at(0).toString() == id && n.at(1).toString().contains(QStringLiteral("Verify File repairs it and overwrites the change")));
        QVERIFY2(told, "the kept row's reason was not told");
    }
    if (state != QLatin1String("whole")) QVERIFY2(!status().contains(QStringLiteral("choose its files")), qPrintable(status()));
    if (!verifyRow) return;
    QVERIFY2(QString(env.info(id).diagnosis).contains(QStringLiteral("so it is not shared. Verify File repairs it")), qPrintable(QString(env.info(id).diagnosis)));
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY(env.engine->verifyDownload(id));
    QStringList seen;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 90000) {
        const TransferInfo t = env.info(id);
        if (seen.isEmpty() || seen.last() != QString(t.statusText)) seen << QString(t.statusText);
        if (t.state == TransferState::Completed && QString(t.statusText).contains(QStringLiteral("seeding")) && !QString(t.statusText).contains(QStringLiteral("not")))
            break;
        QTest::qWait(20);
    }
    qInfo("the statuses of the repair: %s", qPrintable(seen.join(QStringLiteral(" | "))));
    for (const QString &x : std::as_const(seen)) QVERIFY2(!x.contains(QStringLiteral("not all in its folder")), qPrintable(x));
    QFile f(file);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY2(f.readAll() == data, "the file was not repaired");
}

#include "tst_engine_bt.moc"

// [btaway-618] round 6: a finished torrent held at a start because the drive of its folder is away: its row says
// "Waiting for its folder", its tip says why and the way out; the user copied its folder elsewhere and chooses it with
// Change Destination ("the files are here now"): it is checked there and seeds from there, the row's path goes there. A
// later Remove with Delete Files deletes its file there; the folder of before, back by then, is never touched
void TstEngineBt::heldSeedTakenWhereItIsNow()
{
    Env env(QStringLiteral("bt-held-take"));
    const QByteArray data = randomBytes(2 * 1024 * 1024 + 4321, 6182);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 11.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 11.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    auto b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    QTest::qWait(1500);   // its drive noted (the worker's tick)
    const QString inc = QDir::cleanPath(env.engine->incomingDir());
    const QString file = env.info(id).savePath;
    QVERIFY(file.startsWith(inc + QLatin1Char('/')));
    env.engineDown(true);
    b.reset();
    const QString away = env.root + QStringLiteral("/incoming-away");
    const QString now = env.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(inc, away));
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QVERIFY2(QTest::qWaitFor([&] { return !b->be->snapshot(tid).folderWaiting.isEmpty(); }, 10000), "not held");
    QVERIFY2(QTest::qWaitFor([&] { return QString(env.info(id).statusText) == QStringLiteral("Waiting for its folder"); }, 10000),
             qPrintable(QString(env.info(id).statusText)));
    const TransferInfo held = env.info(id);
    qInfo("held: %s | %s | %s", qPrintable(QString(held.statusText)), qPrintable(QString(held.diagnosis)), qPrintable(held.waitingFolder));
    QVERIFY(QString(held.diagnosis).contains(QStringLiteral("is not there now")));
    QCOMPARE(held.waitingFolder, inc);
    QVERIFY(held.state == TransferState::Completed);
    // [btaway-618] 6.18: no take of a torrent (docs/status): the seed's tip says that sharing goes on by itself, without
    // "choose Change Destination"; Change Destination is refused and changes nothing; the folder back: it seeds there
    QVERIFY2(QString(held.diagnosis).endsWith(QStringLiteral("Sharing goes on by itself when the folder is back.")), qPrintable(QString(held.diagnosis)));
    QVERIFY(!held.waitingTakeable);
    QVERIFY(QDir().rename(away, now));   // copied elsewhere (here: moved)
    QVERIFY(!env.engine->setDownloadTarget(id, now));
    QTest::qWait(1500);
    QCOMPARE(env.info(id).waitingFolder, inc);
    QCOMPARE(env.info(id).savePath, file);
    QCOMPARE(QDir::cleanPath(b->be->snapshot(tid).folderWaiting), inc);
    QVERIFY(QDir().rename(now, inc));   // the folder back where it was
    QVERIFY2(QTest::qWaitFor([&] { const TorrentSnapshot x = b->be->snapshot(tid); return x.folderWaiting.isEmpty() && x.finished && x.state != TransferState::Verifying; }, 40000),
             "not back when its folder came back");
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).waitingFolder.isEmpty(); }, 10000), "the row still waits");
    QCOMPARE(env.info(id).savePath, file);
    QVERIFY(!b->be->snapshot(tid).paused);   // it seeds
    env.engineDown(true);
    return;
    QVERIFY(env.engine->setDownloadTarget(id, now));   // (6.17 rows of the take, kept for a later version)
    QVERIFY2(QTest::qWaitFor([&] { const TorrentSnapshot x = b->be->snapshot(tid); return x.folderWaiting.isEmpty() && x.finished && x.state != TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    QTest::qWait(1500);
    const TransferInfo t = env.info(id);
    qInfo("taken: %s | %s", qPrintable(QString(t.statusText)), qPrintable(t.savePath));
    QVERIFY(t.waitingFolder.isEmpty());
    QVERIFY2(t.savePath.startsWith(now + QLatin1Char('/')), qPrintable(t.savePath));
    QVERIFY(!b->be->snapshot(tid).paused);   // it seeds
    QVERIFY(t.state == TransferState::Completed);
    // the folder of before back with the user's file at its name; Remove with Delete Files: the file in the folder taken
    QVERIFY(QDir().mkpath(inc));
    writeFile(file, QByteArray(777, 'u'));
    env.engine->removeDownload(id, FileRemoval::Delete);
    QVERIFY2(QTest::qWaitFor([&] { return !QFileInfo::exists(now + file.mid(inc.size())); }, 20000), "its file in the folder taken stayed");
    QTest::qWait(1000);
    QCOMPARE(readFile(file), QByteArray(777, 'u'));
    env.engineDown(true);
}

// [btaway-618] round 6: an unfinished torrent download held at a start (its drive away); Change Destination through the
// engine takes its files in the folder chosen: what is there is counted, the rest is fetched there, and it finishes there
void TstEngineBt::heldDownloadTakenWhereItIsNow()
{
    Env env(QStringLiteral("bt-held-take-dl"));
    const QByteArray data = randomBytes(3 * 1024 * 1024 + 99, 6183);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 12.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 12.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    // added and paused at once, no peer known; the first half of its file written at its place and checked: unfinished,
    // with data. Paused at the stop: the next start does not run it (its row has no torrent store then)
    auto b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    const QString in = QDir::cleanPath(env.engine->incomingDir());
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    env.engine->pause(id);
    QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(tid).files.size() == 1; }, 30000));
    QTest::qWait(1000);
    const QString path = env.info(id).savePath;
    QVERIFY2(path.startsWith(in + QLatin1Char('/')), qPrintable(path));
    // [btaway-618] review r6: whole pieces only (1 MiB, a multiple of its piece size): a piece half there that its resume
    // data does not list is not the torrent's (the judge's rule), and the file would be refused
    writeFile(path, data.left(1024 * 1024));
    b->be->recheck(tid);
    QVERIFY(QTest::qWaitFor([&] { const TorrentSnapshot x = b->be->snapshot(tid); return x.checksDone > 0 && x.files.at(0).done > 0 && x.state != TransferState::Verifying; }, 30000));
    QTest::qWait(2000);   // its drive noted
    QVERIFY(!b->be->snapshot(tid).finished);
    env.engineDown(true);
    b.reset();
    const QString now = env.root + QStringLiteral("/moved");
    QVERIFY(QDir().rename(in, now));
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QVERIFY2(QTest::qWaitFor([&] { return !b->be->snapshot(tid).folderWaiting.isEmpty(); }, 10000), "not held");
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).waitingFolder == in; }, 10000), qPrintable(env.info(id).waitingFolder));   // (paused: its status says so)
    // [btaway-618] 6.18: no take of a torrent (docs/status): refused, nothing changed; its tip without "choose Change Destination"
    QVERIFY(!env.info(id).waitingTakeable);
    QVERIFY(!QString(env.info(id).diagnosis).contains(QStringLiteral("Change Destination")));
    QVERIFY(!env.engine->setDownloadTarget(id, now));
    QTest::qWait(1500);
    QCOMPARE(env.info(id).waitingFolder, in);
    QCOMPARE(QDir::cleanPath(b->be->snapshot(tid).folderWaiting), in);
    QVERIFY(!QFileInfo::exists(in));   // nothing made at the place of before
    env.engineDown(true);
    return;
    QVERIFY(env.engine->setDownloadTarget(id, now));   // (the rows of the take, kept for a later version)
    env.engine->resume(id);   // (a paused torrent is checked when it runs)
    QVERIFY2(QTest::qWaitFor([&] { const TorrentSnapshot x = b->be->snapshot(tid); return x.folderWaiting.isEmpty() && x.files.size() == 1 && x.state != TransferState::Verifying && x.files.at(0).done > 0; }, 40000),
             "not taken up in the folder chosen");
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    QVERIFY2(env.info(id).savePath.startsWith(now + QLatin1Char('/')), qPrintable(env.info(id).savePath));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(!QFileInfo::exists(in));   // nothing made at the place of before
    env.engineDown(true);
}

// [btaway-618] review r6: Remove with Delete Files while the files of a take are judged (the judge held by a test seam):
// none of the files in the folder taken is proven the torrent's yet (TorrentSnapshot::takePending): nothing there is
// deleted (the delete waits as one without a noted drive; its files are unproven and stay), also after the judge ends
void TstEngineBt::heldTakeDeleteDuringJudge()
{
    QSKIP("[btaway-618] no take of a torrent in 6.18 (Download::takeHeldAt refuses it: docs/status); kept for a later version");
    Env env(QStringLiteral("bt-held-take-del"));
    const QByteArray data = randomBytes(2 * 1024 * 1024 + 1234, 6184);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 12.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 12.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    auto b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    QTest::qWait(1500);   // its drive noted (the worker's tick)
    const QString inc = QDir::cleanPath(env.engine->incomingDir());
    const QString file = env.info(id).savePath;
    env.engineDown(true);
    b.reset();
    const QString now = env.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(inc, env.root + QStringLiteral("/incoming-away")));
    const QString there = now + file.mid(inc.size());
    writeFile(there, QByteArray(777, 'u'));   // the user's own file at its name in the folder chosen
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QVERIFY2(QTest::qWaitFor([&] { return !b->be->snapshot(tid).folderWaiting.isEmpty(); }, 10000), "not held");
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).waitingFolder == inc; }, 10000), qPrintable(env.info(id).waitingFolder));
    const QString hold = env.root + QStringLiteral("/judge-hold");
    writeFile(hold, "hold");
    qputenv("MX_TEST_JUDGE_HOLD", QFile::encodeName(hold));
    const auto unhold = qScopeGuard([&] { qunsetenv("MX_TEST_JUDGE_HOLD"); QFile::remove(hold); });
    QVERIFY(env.engine->setDownloadTarget(id, now));
    QVERIFY2(QTest::qWaitFor([&] { return b->be->snapshot(tid).takePending; }, 10000), "the take is not seen");
    // [btaway-618] review r6 re-check: while its files there are judged its row says it is checked (the text of a check)
    QVERIFY2(QTest::qWaitFor([&] { return QString(env.info(id).statusText) == transferStateText(TransferState::Verifying); }, 10000),
             qPrintable(QString(env.info(id).statusText)));
    QSignalSpy told(env.engine.get(), &TransferService::downloadFilesDeleted);
    env.engine->removeDownload(id, FileRemoval::Delete);
    QVERIFY(QTest::qWaitFor([&] { return !told.isEmpty(); }, 15000));
    qInfo() << "deleted:" << told.first().at(3).toStringList() << "why not:" << told.first().at(5).toStringList();
    QVERIFY(told.first().at(3).toStringList().isEmpty());
    QFile::remove(hold);   // the judge ends: its answer finds the torrent gone
    QTest::qWait(3000);
    QCOMPARE(readFile(there), QByteArray(777, 'u'));
    env.engineDown(true);
    b.reset();
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));   // the next start: the delete that waited
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QTest::qWait(5000);
    QCOMPARE(readFile(there), QByteArray(777, 'u'));
}

// [btaway-618] review r6 recheck (the reviewer's row): as heldTakeDeleteDuringJudge, the file at its name in the folder
// chosen of nothing but zeros of its size (another program's preallocated download): "nothing there is taken for its
// own" while the files are judged, also not by the zeros rule of the delete (provenOwn), also at the next start
void TstEngineBt::heldTakeDeleteDuringJudgeZeros()
{
    QSKIP("[btaway-618] no take of a torrent in 6.18 (Download::takeHeldAt refuses it: docs/status); kept for a later version");
    Env env(QStringLiteral("bt-held-take-delz"));
    const QByteArray data = randomBytes(2 * 1024 * 1024 + 1234, 6184);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 12.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 12.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    auto b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    QTest::qWait(1500);   // its drive noted (the worker's tick)
    const QString inc = QDir::cleanPath(env.engine->incomingDir());
    const QString file = env.info(id).savePath;
    env.engineDown(true);
    b.reset();
    const QString now = env.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(inc, env.root + QStringLiteral("/incoming-away")));
    const QString there = now + file.mid(inc.size());
    const QByteArray users(data.size(), '\0');   // another program's preallocated file at its name in the folder chosen
    writeFile(there, users);
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QVERIFY2(QTest::qWaitFor([&] { return !b->be->snapshot(tid).folderWaiting.isEmpty(); }, 10000), "not held");
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).waitingFolder == inc; }, 10000), qPrintable(env.info(id).waitingFolder));
    const QString hold = env.root + QStringLiteral("/judge-hold");
    writeFile(hold, "hold");
    qputenv("MX_TEST_JUDGE_HOLD", QFile::encodeName(hold));
    const auto unhold = qScopeGuard([&] { qunsetenv("MX_TEST_JUDGE_HOLD"); QFile::remove(hold); });
    QVERIFY(env.engine->setDownloadTarget(id, now));
    QVERIFY2(QTest::qWaitFor([&] { return b->be->snapshot(tid).takePending; }, 10000), "the take is not seen");
    QSignalSpy told(env.engine.get(), &TransferService::downloadFilesDeleted);
    env.engine->removeDownload(id, FileRemoval::Delete);
    QVERIFY(QTest::qWaitFor([&] { return !told.isEmpty(); }, 15000));
    qInfo() << "zeros: deleted:" << told.first().at(3).toStringList() << "why not:" << told.first().at(5).toStringList();
    QVERIFY(told.first().at(3).toStringList().isEmpty());
    QFile::remove(hold);   // the judge ends: its answer finds the torrent gone
    QTest::qWait(3000);
    QVERIFY2(QFileInfo::exists(there) && readFile(there) == users, "the zero file of another program at its name was deleted");
    env.engineDown(true);
    b.reset();
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));   // the next start: the delete that waited
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QTest::qWait(5000);
    QVERIFY2(QFileInfo::exists(there) && readFile(there) == users, "the zero file of another program at its name was deleted");
}

// [btaway-618] round 6, the general rule (the PROOF row): a finished torrent with a row never fetches by itself. Its file
// deleted while OctoMX is closed; at the next start a second node that has everything is there: nothing is downloaded,
// no file appears, the row says that its files are not all in its folder (and that Resume downloads what is missing)
void TstEngineBt::finishedFileGoneNoFetch()
{
    Env env(QStringLiteral("bt-gone-nofetch"));
    const QByteArray data = randomBytes(2 * 1024 * 1024 + 555, 6190);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 20.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 20.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    auto b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    const QString file = env.info(id).savePath;
    QTest::qWait(2000);
    env.engineDown(true);
    b.reset();
    QVERIFY(QFile::remove(file));   // deleted while OctoMX is closed
    qint64 sentBefore = -1;
    for (int k = 0; k < 10; ++k) {   // the seeder's count, once it stands still
        const qint64 x = a.be->snapshot(tid).uploadedSession;
        if (x == sentBefore) break;
        sentBefore = x;
        QTest::qWait(1000);
    }
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QTest::qWait(15000);
    const TorrentSnapshot x = b->be->snapshot(tid);
    const TransferInfo t = env.info(id);
    const qint64 sent = a.be->snapshot(tid).uploadedSession - sentBefore;
    qInfo("after the start: sent by the second node %lld, file there %d (%lld bytes), done %lld, peers %d, row: %s | %s", sent, int(QFileInfo::exists(file)),
          QFileInfo(file).size(), x.totalDone, x.peers, qPrintable(QString(t.statusText)), qPrintable(QString(t.diagnosis)));
    QCOMPARE(sent, 0);
    QVERIFY2(!QFileInfo::exists(file), "a file appeared");
    QVERIFY2(QString(t.statusText).contains(QStringLiteral("its files are not all in its folder (Resume downloads what is missing)")), qPrintable(QString(t.statusText)));
    QVERIFY(t.state == TransferState::Completed);
    QCOMPARE(t.sharing, 0);   // Resume is offered
    // over a restart too: still nothing fetched
    env.engineDown(true);
    b.reset();
    b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QTest::qWait(8000);
    QCOMPARE(a.be->snapshot(tid).uploadedSession - sentBefore, 0);
    QVERIFY2(!QFileInfo::exists(file), "a file appeared after the second start");
    QVERIFY(QString(env.info(id).statusText).contains(QStringLiteral("its files are not all in its folder")));
    // only the user's Resume fetches what is missing
    env.engine->resume(id);
    QVERIFY2(QTest::qWaitFor([&] { return QFileInfo(file).size() == data.size() && b->be->snapshot(tid).finished; }, 60000), "Resume did not fetch it");
    QCOMPARE(readFile(file), data);
    QTest::qWait(2000);
    qInfo("after Resume: %s", qPrintable(QString(env.info(id).statusText)));
    QVERIFY(!QString(env.info(id).statusText).contains(QStringLiteral("not all in its folder")));
    env.engineDown(true);
}

void TstEngineBt::finishedPieceDamagedNoFetch_data()
{
    QTest::addColumn<QString>("how");
    QTest::newRow("normal start") << QStringLiteral("start");
    QTest::newRow("Verify File") << QStringLiteral("verify");
    QTest::newRow("Restart Download") << QStringLiteral("restart");
    QTest::newRow("moved away, Verify File") << QStringLiteral("moved");
    QTest::newRow("gone, Restart Download") << QStringLiteral("goneRestart");
    QTest::newRow("another size, Verify File") << QStringLiteral("sizeVerify");
    QTest::newRow("longer file") << QStringLiteral("longer");
    QTest::newRow("damaged record") << QStringLiteral("record");
}

namespace {
// [btaway-618] round 8c: the backend's full reads of a changed file at a start (judgeChangedAtStart's line)
std::atomic<int> g_changedReads{0};
QtMessageHandler g_prevHandler = nullptr;
void countChangedReads(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (msg.contains(QLatin1String("changed while OctoMX did not run ("))) ++g_changedReads;
    if (g_prevHandler) g_prevHandler(type, ctx, msg);
}
}

// [btaway-618] round 6 (the general rule): a finished row whose file lost a piece while OctoMX was closed (its size
// stays). A normal start (no unclean mark, no check asked for): the change is seen (judgeChangedAtStart) and the file is
// checked in full; nothing is fetched with a seeder there, past libtorrent's optimistic_disk_retry (set to 2 s: it ends the
// upload mode of an auto-managed torrent by itself).
// [btaway-618] round 8c (the meeting with the crash rule): the piece has bytes the torrent cannot account for (a wrong piece
// with bytes that are not zeros: the user's change, or the half-written pieces of a power cut): a plain file of the same
// size keeps its name and the row is kept as changed (the crash fix's state: "a file was changed", not shared, neither
// Pause nor Resume). Resume is no way out: also the backend's own resume (its row runs it) writes nothing into it without a
// check asked for. A second start without the user's act does not read it in full again. Verify File repairs it in place;
// Restart Download is refused (the delete rules keep the changed file, the new torrent would write into it); the changed
// file moved away by the user, Verify File fetches the torrent's file whole at its name and the moved file is untouched.
// "longer file": a changed file of another size keeps the free-name rule (the torrent's file beside it, T4, Resume fetches
// it there). "damaged record": its backend record is damaged as well (a new record, nothing noted about the file, checked in
// full, Worker::holdUntilRow): T4 and the user's Resume lifts it (the engine never runs a completed row by itself)
void TstEngineBt::finishedPieceDamagedNoFetch()
{
    QFETCH(QString, how);
    const bool longer = how == QLatin1String("longer"), damagedRecord = how == QLatin1String("record");
    qputenv("MX_TEST_DISK_RETRY_S", "2");
    struct Unset { ~Unset() { qunsetenv("MX_TEST_DISK_RETRY_S"); } } unset;
    g_changedReads = 0;
    g_prevHandler = qInstallMessageHandler(countChangedReads);
    struct Handler { ~Handler() { qInstallMessageHandler(g_prevHandler); } } handler;
    Env env(QStringLiteral("bt-damage-") + how);
    const QByteArray data = randomBytes(2 * 1024 * 1024 + 777, 6191);
    writeFile(env.root + QStringLiteral("/seed/Sample Show 21.mkv"), data);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    QSignalSpy ready(a.ev, &BitTorrentEvents::seedReady);
    QString err;
    QVERIFY2(a.be->seedLocalFile(env.root + QStringLiteral("/seed/Sample Show 21.mkv"), &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return ready.size() == 1; }, 60000));
    const QString tid = ready.first().at(1).toString();
    const QString torrentFile = env.root + QStringLiteral("/nodeA/bt/torrents/") + tid + QStringLiteral(".torrent");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(torrentFile).size() > 0; }, 10000));
    auto b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    DownloadRequest r;
    r.uri = torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    b->ctl->addPeer(tid, a.endpoint());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    const QString file = env.info(id).savePath;
    QTest::qWait(2000);
    const QString recordFile = env.root + QStringLiteral("/nodeB/bt/torrents/") + tid + QStringLiteral(".json");
    const auto originNoted = [&] {   // what the file was when it finished (a change is told from it at the next start)
        QFile rf(recordFile);
        return rf.open(QIODevice::ReadOnly) && rf.readAll().contains("\"origins\"");
    };
    if (!damagedRecord) QVERIFY2(QTest::qWaitFor(originNoted, 20000), "the file's origin was not noted");
    env.engineDown(true);
    b.reset();
    {   // one piece partly zeroed while OctoMX was closed (the size stays); or bytes added at its end
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(longer ? f.size() : 1024 * 1024 + 100));
        QVERIFY(f.write(longer ? randomBytes(1000, 77) : QByteArray(4096, '\0')) == (longer ? 1000 : 4096));
    }
    const QByteArray damaged = readFile(file);
    if (damagedRecord) {   // its backend record cut short (a disk that lied)
        QFile rf(recordFile);
        QVERIFY(rf.open(QIODevice::ReadOnly));
        const QByteArray was = rf.readAll();
        rf.close();
        QVERIFY(rf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(rf.write(was.left(was.size() / 2)), qint64(was.size() / 2));
    }
    qint64 sentBefore = -1;
    const auto settle = [&] {
        sentBefore = -1;
        for (int k = 0; k < 10; ++k) {
            const qint64 x = a.be->snapshot(tid).uploadedSession;
            if (x == sentBefore) break;
            sentBefore = x;
            QTest::qWait(1000);
        }
    };
    settle();
    const auto startB = [&] {
        b = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeB"));
        if (!b->start()) return false;
        env.engineUp(b->be, b->plugin.get());
        if (!QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty() && env.info(id).state == TransferState::Completed; }, 10000)) return false;
        b->ctl->addPeer(tid, a.endpoint());
        return true;
    };
    QVERIFY(startB());
    const auto status = [&] { return QString(env.info(id).statusText); };
    if (longer || damagedRecord) {
        QVERIFY2(QTest::qWaitFor([&] { return status().contains(QStringLiteral("its files are not all in its folder")); }, 30000), qPrintable(status()));
        QTest::qWait(10000);   // past optimistic_disk_retry (2 s here)
        const qint64 sent = a.be->snapshot(tid).uploadedSession - sentBefore;
        qInfo("after the start: sent %lld, row: %s, at %s", sent, qPrintable(status()), qPrintable(env.info(id).savePath));
        QCOMPARE(sent, 0);
        QCOMPARE(env.info(id).sharing, 0);   // Resume is offered
        if (longer) QVERIFY2(env.info(id).savePath != file, qPrintable(env.info(id).savePath));   // the free name beside it
        env.engine->resume(id);
        QVERIFY2(QTest::qWaitFor([&] { return readFile(env.info(id).savePath) == data && b->be->snapshot(tid).finished; }, 60000), "Resume did not fetch it");
        if (longer) QCOMPARE(readFile(file), damaged);   // never written into
        QTest::qWait(2000);
        QVERIFY(!status().contains(QStringLiteral("not all in its folder")));
        env.engineDown(true);
        return;
    }
    // kept at its name, kept as changed
    QVERIFY2(QTest::qWaitFor([&] { return status().contains(QStringLiteral("a file was changed")); }, 30000), qPrintable(status()));
    QCOMPARE(env.info(id).savePath, file);
    QCOMPARE(g_changedReads.load(), 1);
    QCOMPARE(env.info(id).sharing, -1);   // neither Pause nor Resume
    if (how == QLatin1String("verify")) {
        QVERIFY(env.engine->verifyDownload(id));
        QVERIFY2(QTest::qWaitFor([&] { return readFile(file) == data && b->be->snapshot(tid).finished; }, 60000), "Verify File did not repair it");
        QCOMPARE(env.info(id).savePath, file);   // repaired in place
        QTest::qWait(2000);
        qInfo("after Verify File: %s", qPrintable(status()));
        QVERIFY(!status().contains(QStringLiteral("a file was changed")));
        env.engineDown(true);
        return;
    }
    if (how == QLatin1String("restart")) {   // refused: the delete rules would keep the file and the new torrent write into it
        QString why;
        QVERIFY(!env.engine->canRestartDownload(id, &why));
        QVERIFY2(why.contains(QStringLiteral("Restart Download would write into it")), qPrintable(why));
        QVERIFY(!env.engine->restartDownload(id));
        QTest::qWait(8000);
        QCOMPARE(a.be->snapshot(tid).uploadedSession - sentBefore, 0);
        QCOMPARE(readFile(file), damaged);
        QCOMPARE(env.info(id).savePath, file);
        QVERIFY(status().contains(QStringLiteral("Verify File repairs it")));
        env.engineDown(true);
        return;
    }
    if (how == QLatin1String("goneRestart")) {   // nothing at its name: nothing to write over, Restart Download is offered
        QVERIFY(QFile::remove(file));
        // (Windows, a drive without POSIX deletes, and wine: a deleted file keeps its name until the last program that has
        // it open closes it; until then it is there)
        QElapsedTimer gone;
        gone.start();
        const bool away = QTest::qWaitFor([&] { return !QFileInfo::exists(file); }, 60000);
        qInfo("deleted: its name was free after %lld ms (%d)", gone.elapsed(), int(away));
        QVERIFY(away);
        QString why;
        QVERIFY2(env.engine->canRestartDownload(id, &why), qPrintable(why));
        QVERIFY(env.engine->restartDownload(id));
        int tick = 0;
        QVERIFY2(QTest::qWaitFor([&] {
            if (tick++ % 40 == 0) b->ctl->addPeer(tid, a.endpoint());
            return env.info(id).state == TransferState::Completed && readFile(env.info(id).savePath) == data;
        }, 90000), qPrintable(status()));
        env.engineDown(true);
        return;
    }
    if (how == QLatin1String("sizeVerify")) {   // another size now: Verify cannot read it, Restart is not named (refused)
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::Append));
            QCOMPARE(f.write(randomBytes(500, 78)), qint64(500));
        }
        const QByteArray longer = readFile(file);
        QVERIFY(!env.engine->canRestartDownload(id));
        QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
        env.engine->verifyDownload(id);
        QVERIFY(QTest::qWaitFor([&] { return !notices.isEmpty(); }, 20000));
        const QString text = notices.last().at(1).toString();
        qInfo("Verify File: %s | %s", qPrintable(text), qPrintable(status()));
        QVERIFY2(text.contains(QStringLiteral("Restart Download would write into it")), qPrintable(text));
        QVERIFY2(status().contains(QStringLiteral("a file was changed")) && !status().contains(QStringLiteral("Restart")), qPrintable(status()));
        QCOMPARE(readFile(file), longer);
        env.engineDown(true);
        return;
    }
    if (how == QLatin1String("moved")) {   // the user keeps the changed file: moved away, then Verify File fetches the torrent's
        const QString kept = env.root + QStringLiteral("/kept-by-the-user.mkv");
        QVERIFY(QFile::rename(file, kept));
        QVERIFY(env.engine->verifyDownload(id));
        int tick = 0;
        QVERIFY2(QTest::qWaitFor([&] {
            if (tick++ % 40 == 0) b->ctl->addPeer(tid, a.endpoint());
            return readFile(file) == data && b->be->snapshot(tid).finished;
        }, 60000), qPrintable(QStringLiteral("Verify File did not fetch it: ") + status()));
        QCOMPARE(env.info(id).savePath, file);
        QCOMPARE(readFile(kept), damaged);
        env.engineDown(true);
        return;
    }
    QTest::qWait(10000);   // past optimistic_disk_retry (2 s here)
    QCOMPARE(a.be->snapshot(tid).uploadedSession - sentBefore, 0);
    QCOMPARE(readFile(file), damaged);
    // Resume is no way out: the engine's (refused: its row is kept as changed), and the backend's own (its row runs it, the
    // user resumed it) without a check asked for
    env.engine->resume(id);
    b->be->resumeTorrent(tid);
    b->be->setSeedingPaused(tid, false);
    QTest::qWait(8000);
    qInfo("after Resume: sent %lld, row: %s", a.be->snapshot(tid).uploadedSession - sentBefore, qPrintable(status()));
    QCOMPARE(a.be->snapshot(tid).uploadedSession - sentBefore, 0);
    QCOMPARE(readFile(file), damaged);
    QVERIFY(status().contains(QStringLiteral("a file was changed")));
    {   // [btaway-618] round 8d: Select Files on it is refused with its reason (it would run and write into the file)
        QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
        env.engine->setWantedFiles(id, {-1});
        QVERIFY2(QTest::qWaitFor([&] { return !notices.isEmpty(); }, 5000), "Select Files was not refused");
        QVERIFY2(notices.last().at(1).toString().contains(QStringLiteral("Verify File repairs it and overwrites the change")), qPrintable(notices.last().at(1).toString()));
        QVERIFY(env.info(id).state == TransferState::Completed && status().contains(QStringLiteral("a file was changed")));
    }
    {   // [btfix9-618] nor moved to the other session ("only over I2P"): refused with its reason, not offered
        // [uifix-618] still told as a torrent (the tip of its greyed Pause, the Network column)
        QCOMPARE(env.info(id).i2pMode, 0);
        QVERIFY(env.info(id).i2pLocked);
        QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
        QVERIFY(!env.engine->setI2pMode(id, int(I2pMode::Only)));
        QVERIFY2(!notices.isEmpty() && notices.last().at(1).toString().contains(QStringLiteral("Verify File repairs it and overwrites the change")),
                 "the move to I2P was not refused with the row's reason");
        QCOMPARE(b->be->torrentI2pMode(tid), I2pMode::Off);
        QVERIFY(status().contains(QStringLiteral("a file was changed")));
    }
    // a second start without the user's act: the same state, the file not read in full again
    env.engineDown(true);
    b.reset();
    settle();
    QVERIFY(startB());
    QVERIFY2(QTest::qWaitFor([&] { return status().contains(QStringLiteral("a file was changed")); }, 30000), qPrintable(status()));
    QTest::qWait(8000);
    QCOMPARE(g_changedReads.load(), 1);
    QCOMPARE(a.be->snapshot(tid).uploadedSession - sentBefore, 0);
    QCOMPARE(readFile(file), damaged);
    QCOMPARE(env.info(id).sharing, -1);
    env.engineDown(true);
}
