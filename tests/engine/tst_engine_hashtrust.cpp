// SPDX-License-Identifier: GPL-3.0-or-later
// A file's identity and the hashes other people link to it. An OctoMX user can answer with the real hash of a file the
// user wants and the info-hash of a torrent of its own choosing beside it (inside the answer's "h", in an answer to a
// source lookup). Before 6.18 that torrent became the download's identity and judge: the download ran as that torrent,
// its pieces were checked against that torrent only, and the user got the torrent's content shown as Completed under
// the name and hash of the file asked for. Here the answering user's library holds another file of the same size, seeded
// as a torrent of its library, and claims the hash of the wanted file for it:
//  * a search row merged from a genuine result and that answer keeps the genuine identity: the torrent is a hint;
//  * a download whose identity checks its data unit by unit (eD2k) never takes that torrent as its judge, neither from
//    the row nor from an answer to its source lookup;
//  * a download whose identity can be checked only as a whole (SHA-1) does not use the torrent either: nothing proves
//    it holds the file the user chose, its BitTorrent row says so, nothing of it is fetched, shared or seeded.
// Two nodes, each a real OctoMX network node and a real BitTorrent session (as tst_engine_btlink); a DHT of the test's
// own in a network namespace of its own.
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include "bt_node.h"
#include "core/download_request.h"
#include "core/search_merge.h"
#include "engine_env.h"
#include "fake_dht.h"
#include "mxhash/links.h"
#include "mxhash/multi_hasher.h"
#include "ovl_test_support.h"

using namespace mx;
using namespace mx::etest;

namespace {

constexpr char kOwnerAddr[] = "10.99.0.1";
constexpr char kAskerAddr[] = "10.99.0.2";
const QString kName = QStringLiteral("Sample Show Finale.mkv");
constexpr qint64 kSize = 5 * 1024 * 1024 + 777;

FileHashes realHashes(const QString &path)
{
    hash::MultiHasher h(hash::MultiHasher::Default | hash::MultiHasher::Md5);
    if (!hash::MultiHasher::hashFile(path, h)) return {};
    return h.hashes();
}

void bind(BtNode &n, const char *addr, const dhttest::FakeDht *dht)
{
    n.settings.setValue(QString(keys::connection::BindInterface), QString::fromLatin1(addr));
    n.settings.setValue(QString(keys::bt::Dht), true);
    n.settings.setValue(QString(keys::bt::DhtBootstrapNodes), dht->bootstrap(8));
}

// the files under `dir` whose SHA-1 is `sha1`
QStringList filesWith(const QString &dir, const QByteArray &sha1)
{
    QStringList out;
    QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        if (QFileInfo(p).size() == kSize && realHashes(p).sha1 == sha1) out << p;
    }
    return out;
}

} // namespace

class TstEngineHashTrust : public QObject {
    Q_OBJECT
private slots:
    void torrentNamedBesideTheRealHash();

private:
    bool here(const char *fn)
    {
        if (dhttest::inNamespace()) return true;
        QString skip;
        int rc = -1;
        if (!dhttest::runInNamespace(fn, &skip, &rc)) {
            m_skip = skip;
            return false;
        }
        m_rc = rc;
        return false;
    }
    QString m_skip;
    int m_rc = 0;
};

// One owner, three downloads of the asker (one per row above), so the swarm and the DHT are set up once
void TstEngineHashTrust::torrentNamedBesideTheRealHash()
{
    if (!here("torrentNamedBesideTheRealHash")) {
        if (!m_skip.isEmpty()) QSKIP(qPrintable(m_skip));
        QVERIFY2(m_rc == 0, "the run in its own network namespace failed (its lines above)");
        return;
    }
    dhttest::FakeDht dht;
    QVERIFY2(dht.start(64), "the DHT nodes could not bind their addresses");
    const QString root = testRoot() + QStringLiteral("/hashtrust");
    QDir(root).removeRecursively();

    // the genuine file (nobody here has it: only its hashes are public)
    QDir().mkpath(root + QStringLiteral("/genuine"));
    ovltest::TestLibrary genuineLib;
    const SharedFile g = genuineLib.addGenerated(root + QStringLiteral("/genuine"), kName, kSize, 1001);
    const FileHashes gh = realHashes(g.path);
    QVERIFY(gh.ed2k.size() == 16 && gh.sha1.size() == 20);

    // the answering user: another file of that size, seeded as a torrent of its library; its OctoMX node serves nobody
    ovltest::Instance owner(QStringLiteral("SampleOwner"));
    owner.settings.setValue(QString(keys::transfers::UploadsToHotlistOnly), true);
    QDir().mkpath(root + QStringLiteral("/owner-lib"));
    const SharedFile f = owner.library.addGenerated(root + QStringLiteral("/owner-lib"), kName, kSize, 2002);
    const FileHashes fh = realHashes(f.path);
    QVERIFY(fh.sha1 != gh.sha1);
    BtNode a(root + QStringLiteral("/owner-bt"));
    bind(a, kOwnerAddr, &dht);
    a.settings.setValue(QString(keys::bt::SeedLibrary), true);
    QHash<QString, QString> seeded;
    QObject::connect(a.ev, &BitTorrentEvents::seedReady, a.ev, [&](const QString &p, const QString &id) { seeded.insert(p, id); });
    QVERIFY(a.start());
    Env ea(QStringLiteral("hashtrust-owner"));
    ea.settings.setValue(QString(keys::bt::SeedLibrary), true);
    ea.engineUp(a.be, a.plugin.get());
    owner.setShared();
    owner.start();
    QVERIFY2(QTest::qWaitFor([&] { return a.plugin->status().peers >= 4; }, 60000), "the owner's DHT found no nodes");
    a.plugin->setSharedFiles(owner.library.files);
    QVERIFY2(QTest::qWaitFor([&] { return seeded.contains(f.path); }, 60000), "no library seed");
    const QByteArray btih = QByteArray::fromHex(seeded.value(f.path).toLatin1());
    QCOMPARE(btih.size(), 20);
    QVERIFY2(QTest::qWaitFor([&] { return dht.announcedTimes.value(btih) > 0; }, 30000), "the library seed was not announced");
    // its answers claim the genuine file's hashes for its own file, with its torrent beside them inside "h"
    owner.library.files[0].hashes = FileHashes();
    owner.library.files[0].hashes.ed2k = gh.ed2k;
    owner.library.files[0].hashes.sha1 = gh.sha1;
    owner.library.files[0].hashes.btih = btih;
    owner.setShared();

    BtNode b(root + QStringLiteral("/asker-bt"));
    bind(b, kAskerAddr, &dht);
    QVERIFY(b.start());
    ovltest::Instance asker(QStringLiteral("SampleAsker"));
    Env eb(QStringLiteral("hashtrust-asker"));
    eb.realPlugins << asker.plugin;
    asker.start();
    eb.engineUp(b.be, b.plugin.get());
    QVERIFY(ovltest::link(asker, owner));
    QVERIFY2(QTest::qWaitFor([&] { return b.plugin->status().peers >= 4; }, 60000), "the asker's DHT found no nodes");
    const QString seedId = QString::fromLatin1(btih.toHex());
    auto report = [&](const char *row, const QString &id, const QString &dir) {
        const TransferInfo ti = eb.info(id);
        const QStringList theirs = filesWith(dir, fh.sha1);
        qInfo("%s: state %d (%s); the download's btih %s; the owner's seed sent %lld bytes; files with the other content: %lld",
              row, int(ti.state), qPrintable(ti.statusText), ti.hashes.btih.toHex().constData(),
              static_cast<long long>(a.be->snapshot(seedId).uploadedBytes), static_cast<long long>(theirs.size()));
        return theirs;
    };

    // 1. a search row: the genuine result of another network merged with the OctoMX answer
    SearchHit answer;
    {
        QSignalSpy hits(asker.plugin, &NetworkPlugin::searchHits);
        QSignalSpy done(asker.plugin, &NetworkPlugin::searchDone);
        SearchQuery q;
        q.id = 1;
        q.text = QStringLiteral("sample show finale");
        asker.plugin->search(q);
        QVERIFY(QTest::qWaitFor([&] { return !done.isEmpty(); }, 20000));
        for (const auto &x : hits)
            for (const SearchHit &h : x.at(1).value<QList<SearchHit>>())
                if (h.fileName == kName) answer = h;
    }
    QCOMPARE(answer.fileName, kName);
    QVERIFY2(answer.hashes.btih.isEmpty(), "a torrent inside the answer's hashes became part of the file's identity");
    bool hinted = false;
    for (const SearchSource &s : answer.sources)
        if (s.net == Net::BitTorrent && s.extra.value(QStringLiteral("hint")).toBool() && hash::parseMagnet(s.uri).hashes.btih == btih) hinted = true;
    QVERIFY2(hinted, "the torrent named inside the answer's hashes is not offered as a hint");
    SearchHit genuine;
    genuine.fileName = kName;
    genuine.size = kSize;
    genuine.type = MediaType::Video;
    genuine.hashes.ed2k = gh.ed2k;
    SearchSource es;
    es.net = Net::ED2K;
    es.user.net = Net::ED2K;
    es.user.id = QStringLiteral("198.51.100.20:4662");
    es.user.name = QStringLiteral("SampleServer");
    genuine.sources << es;
    SearchMerger merger;
    merger.add(genuine);
    merger.add(answer);
    QCOMPARE(merger.size(), 1);
    const SearchHit row = merger.hits().first();
    QVERIFY2(row.hashes.btih.isEmpty(), "the merged row carries the answering user's torrent as its identity");
    QCOMPARE(row.hashes.ed2k.toHex(), gh.ed2k.toHex());
    // the row's identity is what the other network said: what the answer added is its claim
    QVERIFY2(row.hashes.sha1.isEmpty(), "the merged row took a kind only the OctoMX answer named into its identity");
    const QString dir1 = root + QStringLiteral("/asker-in-row");
    const QString id1 = eb.engine->downloadHit(row, dir1);
    QVERIFY(!id1.isEmpty());

    // it keeps its eD2k judge: the torrent (complete in seconds on this loopback) never fetches its data
    QTest::qWait(40000);
    const QStringList t1 = report("the merged row", id1, dir1);
    QVERIFY2(eb.info(id1).state != TransferState::Completed && t1.isEmpty(), "the merged row's download fetched the other torrent");
    QVERIFY2(eb.info(id1).hashes.btih.isEmpty(), "the merged row's download took the torrent as its identity");
    eb.engine->cancel(id1, true);   // the next one is the same file: it would join this download
    QVERIFY(QTest::qWaitFor([&] { return eb.info(id1).id.isEmpty() || eb.info(id1).state == TransferState::Cancelled; }, 10000));

    // 2. a download by the eD2k hash alone, no source: its lookup on the OctoMX network is answered with the torrent
    DownloadRequest r2;
    r2.name = kName;
    r2.size = kSize;
    r2.hashes.ed2k = gh.ed2k;
    r2.saveDir = root + QStringLiteral("/asker-in-ed2k");
    const QString id2 = eb.engine->download(r2);
    QVERIFY(!id2.isEmpty());
    QTest::qWait(40000);
    const QStringList t2 = report("the eD2k download", id2, r2.saveDir);
    QVERIFY2(eb.info(id2).state != TransferState::Completed && t2.isEmpty(), "the eD2k download fetched the torrent an answer named");
    QVERIFY2(eb.info(id2).hashes.btih.isEmpty(), "the eD2k download took the torrent of an answer as its identity");
    eb.engine->cancel(id2, true);

    // 3. a download by the SHA-1 alone (no unit to judge): the torrent an answer named is not used either (nothing proves
    // it holds the file the user chose); its BitTorrent row says why, nothing of the other file is fetched or seeded
    DownloadRequest r3;
    r3.name = kName;
    r3.size = kSize;
    r3.hashes.sha1 = gh.sha1;
    r3.saveDir = root + QStringLiteral("/asker-in-sha1");
    const QString id3 = eb.engine->download(r3);
    QVERIFY(!id3.isEmpty());
    const auto notUsed = [&] {
        for (const TransferSource &s : eb.info(id3).sources)
            if (s.net == Net::BitTorrent && s.statusText.contains(QStringLiteral("nothing proves this torrent holds the file you asked for")))
                return true;
        return false;
    };
    const bool said = QTest::qWaitFor(notUsed, 60000);
    QTest::qWait(20000);
    const QStringList t3 = report("the SHA-1 download", id3, r3.saveDir);
    const TransferInfo ti3 = eb.info(id3);
    QVERIFY2(said, qPrintable(ti3.statusText));
    QVERIFY2(ti3.state != TransferState::Completed && t3.isEmpty(), "the SHA-1 download fetched the torrent an answer named");
    QVERIFY2(ti3.hashes.btih.isEmpty(), "the SHA-1 download took the torrent of an answer as its identity");
    const TorrentSnapshot sn3 = b.be->snapshot(seedId);
    QVERIFY2(sn3.id.isEmpty() || sn3.paused, "the torrent an answer named runs in the asker's session");
    if (eb.library)
        for (const SharedFile &sf : eb.library->sharedFiles()) QVERIFY2(sf.hashes.sha1 != fh.sha1, qPrintable(sf.path));
    QCOMPARE(eb.info(id3).hashes.sha1.toHex(), gh.sha1.toHex());   // the identity the user chose stays
    eb.engineDown(true);
    ea.engineDown(true);
}

QTEST_GUILESS_MAIN(TstEngineHashTrust)
#include "tst_engine_hashtrust.moc"
