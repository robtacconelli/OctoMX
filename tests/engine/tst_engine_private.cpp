// SPDX-License-Identifier: GPL-3.0-or-later
// [priv-618] A private torrent (BEP 27: "private" in its info dictionary) names its own trackers and peers only. Its
// download told the other networks about it all the same: every source lookup carried its info-hash to every network
// that finds sources (the OctoMX network's lookup reaches every node of it, with the user's name), the hash link lookup
// did the same, and once its file was hashed a hash link that ties its info-hash to the file's eD2k / SHA-1 hashes was
// kept and published with the file's name. A torrent without the flag is told as before (the control).
#include <QtCore/QElapsedTimer>
#include <QtTest/QTest>

#include "core/dao.h"
#include "core/library.h"
#include "engine_env.h"

using namespace mx;
using namespace mx::etest;

namespace {

const QString kName = QStringLiteral("Sample Show S01E01.mkv");

struct Seen {
    bool done = false;
    bool hashed = false;            // the library's hashes of the finished file reached the download
    int overlayFinds = 0;           // source lookups the OctoMX network was asked for, after the metadata was there
    int ed2kFinds = 0;
    int linkLookups = 0;            // hash link lookups
    QList<FileHashes> published;    // hash links handed to the OctoMX network
    bool linkKept = false;          // a hash link with the info-hash in the profile's database
};

Seen runOne(bool priv)
{
    Seen out;
    Env env(priv ? QStringLiteral("priv-yes") : QStringLiteral("priv-no"), true);
    FakeTorrentBackend be;
    be.metadataDelayMs = 50;
    const QByteArray data = randomBytes(3 * 1024 * 1024 + 7, priv ? 41 : 42);
    const QString tid = be.makeTorrent(kName, {{kName, data}}, 256 * 1024);
    be.known[tid].isPrivate = priv;
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 3;
    auto *overlay = env.addPlugin(Net::Overlay, NetworkPlugin::CanFindSources | NetworkPlugin::CanHashLinks | NetworkPlugin::CanSearch);
    auto *ed2k = env.addPlugin(Net::ED2K, NetworkPlugin::CanFindSources | NetworkPlugin::CanSearch);
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:%1&dn=%2").arg(tid, kName));
    if (id.isEmpty()) return out;
    // a magnet link: before its metadata nobody knows that it is private (see the report); from then on it is
    if (!QTest::qWaitFor([&] { return env.info(id).size == data.size(); }, 10000)) return out;
    QTest::qWait(2300);   // Find Sources Now within 2 s of the last ask with the same hashes is one ask (Download::findSources)
    overlay->findSourcesCalls.clear();
    overlay->hashLinkLookups.clear();
    ed2k->findSourcesCalls.clear();
    env.engine->findMoreSources(id);   // Find Sources Now
    out.done = env.waitDone(id, 60000);
    out.hashed = QTest::qWaitFor([&] { return !env.info(id).hashes.ed2k.isEmpty(); }, 20000);
    QTest::qWait(500);
    out.overlayFinds = int(overlay->findSourcesCalls.count(id));
    out.ed2kFinds = int(ed2k->findSourcesCalls.count(id));
    out.linkLookups = int(overlay->hashLinkLookups.size());
    out.published = overlay->publishedLinks;
    FileHashes bt;
    bt.btih = QByteArray::fromHex(tid.toLatin1());
    for (const HashLinkRecord &r : HashLinksDao(env.db.get()).find(bt))
        if (r.hashes.btih == bt.btih) out.linkKept = true;
    qInfo("%s torrent: done %d, hashed %d, OctoMX lookups %d, eD2k lookups %d, hash link lookups %d, links published %d, kept %d",
          priv ? "private" : "public", out.done, out.hashed, out.overlayFinds, out.ed2kFinds, out.linkLookups,
          int(out.published.size()), out.linkKept);
    env.engineDown(true);
    return out;
}

} // namespace

class TstEnginePrivate : public QObject {
    Q_OBJECT
private slots:
    void privateTorrentToldToNoOtherNetwork();
    void publicTorrentToldAsBefore();
    void privateTorrentToldToNoOtherNetworkAfterARestart();
    void magnetAsksOtherNetworksAfterItsFileList();
    void hybridLinkNamesNoTorrentBeforeItsFileList();
    void hybridLinksWaitForTheFlag_data();
    void hybridLinksWaitForTheFlag();
};

void TstEnginePrivate::privateTorrentToldToNoOtherNetwork()
{
    const Seen s = runOne(true);
    QVERIFY(s.done);
    QVERIFY2(s.hashed, "the library's hashes of the finished file did not reach the download");
    QCOMPARE(s.overlayFinds, 0);
    QCOMPARE(s.ed2kFinds, 0);
    QCOMPARE(s.linkLookups, 0);
    QVERIFY2(s.published.isEmpty(), "a hash link of the private torrent was published");
    QVERIFY2(!s.linkKept, "a hash link of the private torrent was kept");
}

void TstEnginePrivate::publicTorrentToldAsBefore()
{
    const Seen s = runOne(false);
    QVERIFY(s.done);
    QVERIFY(s.hashed);
    QVERIFY(s.overlayFinds > 0);
    QVERIFY(s.linkLookups > 0);
    bool withBtih = false;
    for (const FileHashes &h : s.published)
        if (!h.btih.isEmpty() && !h.ed2k.isEmpty()) withBtih = true;
    QVERIFY2(withBtih, "the control: a public torrent's hash link is published");
    QVERIFY(s.linkKept);
}

// The same private torrent after a restart of the program: libtorrent adds it again from its resume data and the engine
// learns the flag from the torrent's first snapshot with metadata. The lookups of the start must not go out before that
// (the flag a file list showed is kept in the saved state)
void TstEnginePrivate::privateTorrentToldToNoOtherNetworkAfterARestart()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("priv-restart"), true);
    be.metadataDelayMs = 50;
    const QByteArray data = randomBytes(3 * 1024 * 1024 + 7, 43);
    const QString tid = be.makeTorrent(kName, {{kName, data}}, 256 * 1024);
    be.known[tid].isPrivate = true;
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 3;
    auto *overlay = env.addPlugin(Net::Overlay, NetworkPlugin::CanFindSources | NetworkPlugin::CanHashLinks | NetworkPlugin::CanSearch);
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:%1&dn=%2").arg(tid, kName));
    QVERIFY(!id.isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).size == data.size(); }, 10000));
    QTest::qWait(1000);
    QVERIFY(env.info(id).state != TransferState::Completed);
    env.engineDown(true);
    be.active.clear();              // the program ended: the next session adds the torrent again
    be.metadataDelayMs = 1500;      // its first snapshot with metadata comes a moment after the add (libtorrent's thread)
    overlay->findSourcesCalls.clear();
    overlay->hashLinkLookups.clear();
    env.engineUp(&be);
    QTest::qWait(4000);
    const int finds = int(overlay->findSourcesCalls.count(id)), links = int(overlay->hashLinkLookups.size());
    qInfo("after the restart: OctoMX source lookups %d, hash link lookups %d (state %d)", finds, links, int(env.info(id).state));
    QVERIFY2(finds == 0 && links == 0, "a private torrent was asked about on the OctoMX network after a restart");
    env.engineDown(true);
}

// A magnet link (an info-hash, no file hash) is told to no other network before its file list shows whether the torrent
// is private: the first lookups wait for it. A public torrent is then asked about at once; a private one never
void TstEnginePrivate::magnetAsksOtherNetworksAfterItsFileList()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("priv-first"), true);
    be.metadataDelayMs = 2500;
    const QByteArray data = randomBytes(3 * 1024 * 1024 + 9, 44);
    const QString tid = be.makeTorrent(kName, {{kName, data}}, 256 * 1024);
    be.known[tid].peers = 3;
    auto *overlay = env.addPlugin(Net::Overlay, NetworkPlugin::CanFindSources | NetworkPlugin::CanHashLinks | NetworkPlugin::CanSearch);
    env.engineUp(&be);
    const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:%1&dn=%2").arg(tid, kName));
    QVERIFY(!id.isEmpty());
    QTest::qWait(1500);
    const int before = int(overlay->findSourcesCalls.count(id)) + int(overlay->hashLinkLookups.size());
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).size == data.size(); }, 10000));
    QVERIFY(QTest::qWaitFor([&] { return overlay->findSourcesCalls.count(id) > 0; }, 5000));
    qInfo("OctoMX lookups before the file list: %d; after it: %d", before, int(overlay->findSourcesCalls.count(id)));
    QCOMPARE(before, 0);
    env.engineDown(true);
}

// The user's own link names a SHA-1 and a torrent. Before the torrent's file list shows whether it is private, the
// other networks are asked by the SHA-1 only: no info-hash, no name (the name may be the torrent's title), no name search,
// no link that carries the info-hash. Once the list shows a public torrent, the name goes too
void TstEnginePrivate::hybridLinkNamesNoTorrentBeforeItsFileList()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("priv-hybrid"), true);
    env.tuning.nameSearchDelayMs = 0;
    be.metadataDelayMs = 3000;
    const QByteArray data = randomBytes(3 * 1024 * 1024 + 9, 45);
    const QString tid = be.makeTorrent(kName, {{kName, data}}, 256 * 1024);
    be.known[tid].peers = 3;
    auto *overlay = env.addPlugin(Net::Overlay, NetworkPlugin::CanFindSources | NetworkPlugin::CanHashLinks | NetworkPlugin::CanSearch);
    env.engineUp(&be);
    DownloadRequest r;
    r.name = kName;
    r.size = data.size();
    r.hashes = hashesOf(data, 1);
    r.hashes.btih = QByteArray::fromHex(tid.toLatin1());
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    QTest::qWait(2000);
    int withBtih = 0, withName = 0;
    for (const auto &c : std::as_const(overlay->findCalls)) withBtih += c.first.btih.isEmpty() ? 0 : 1;
    for (const QString &n : std::as_const(overlay->findNames)) withName += n.isEmpty() ? 0 : 1;
    int linksWithBtih = 0;
    for (const FileHashes &l : std::as_const(overlay->publishedLinks)) linksWithBtih += l.btih.isEmpty() ? 0 : 1;
    const int asked = int(overlay->findCalls.size()), searched = int(overlay->searches.size());
    qInfo("before the file list: %d lookups (%d with the info-hash, %d with a name), %d name searches, %d links with the info-hash",
          asked, withBtih, withName, searched, linksWithBtih);
    QVERIFY2(asked > 0, "the chosen SHA-1 was not looked up");
    QCOMPARE(withBtih, 0);
    QCOMPARE(withName, 0);
    QCOMPARE(searched, 0);
    QCOMPARE(linksWithBtih, 0);
    QVERIFY(QTest::qWaitFor([&] {
        for (const QString &n : std::as_const(overlay->findNames)) if (!n.isEmpty()) return true;
        return false;
    }, 10000));   // public: the name goes once the list is known
    env.engineDown(true);
}

// The user's own link names a SHA-1, an eD2k hash and a torrent; eD2k sends the file while the torrent's file list,
// which shows whether it is private, comes only later. Before the list, a link that goes out carries no name and no
// info-hash (the name may be a private torrent's title). Once the list shows a public torrent, the links go out with
// the name and the info-hash; a private one: never
void TstEnginePrivate::hybridLinksWaitForTheFlag_data()
{
    QTest::addColumn<bool>("priv");
    QTest::newRow("public") << false;
    QTest::newRow("private") << true;
}

void TstEnginePrivate::hybridLinksWaitForTheFlag()
{
    QFETCH(bool, priv);
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("priv-links-%1").arg(int(priv)), true);
    be.metadataDelayMs = 20000;
    const QByteArray data = randomBytes(3 * 1024 * 1024 + 11, priv ? 47 : 46);
    const QString tid = be.makeTorrent(kName, {{kName, data}}, 256 * 1024);
    be.known[tid].isPrivate = priv;
    be.known[tid].peers = 0;
    auto *overlay = env.addPlugin(Net::Overlay, NetworkPlugin::CanFindSources | NetworkPlugin::CanHashLinks);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 4 << 20;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k-peer://192.0.2.66:4662"), c, QStringLiteral("edpeer"));
    env.engineUp(&be);
    DownloadRequest r;
    r.name = kName;
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.hashes.btih = QByteArray::fromHex(tid.toLatin1());
    r.sources = {s};
    QElapsedTimer t0;
    t0.start();
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    QTest::qWait(int(qMax<qint64>(0, 18000 - t0.elapsed())));   // just before the file list
    auto count = [&](int *named, int *withBtih) {
        *named = 0;
        *withBtih = 0;
        for (int i = 0; i < overlay->publishedLinks.size(); ++i) {
            *named += overlay->publishedNames.value(i).isEmpty() ? 0 : 1;
            *withBtih += overlay->publishedLinks.at(i).btih.isEmpty() ? 0 : 1;
        }
    };
    int named = 0, withBtih = 0;
    count(&named, &withBtih);
    const int before = int(overlay->publishedLinks.size());
    qInfo("before the file list: %d links published, %d with a name, %d with the info-hash; state %d", before, named, withBtih,
          int(env.info(id).state));
    QCOMPARE(named, 0);
    QCOMPARE(withBtih, 0);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));   // the file list comes
    QTest::qWait(3000);
    count(&named, &withBtih);
    qInfo("after the file list (%s): %d links published, %d with a name, %d with the info-hash", priv ? "private" : "public",
          int(overlay->publishedLinks.size()), named, withBtih);
    if (priv) {
        QCOMPARE(named, 0);
        QCOMPARE(withBtih, 0);
    } else {
        QVERIFY2(named > 0 && withBtih > 0, "the links were not published again with the name and the info-hash");
    }
    env.engineDown(true);
}

QTEST_GUILESS_MAIN(TstEnginePrivate)
#include "tst_engine_private.moc"
