// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine tests [merge-1]: copies matched only by name and size. One judge verifies every
// block (BitTorrent pieces, else eD2k part hashes, else the whole-file hash); the first verified
// unit confirms a network, failed units ban the source and drop the network after a few, the
// waste cap keeps an unconfirmed network to a few units, completion checks every known hash kind
// and reports a disagreement in plain words, the plain-file side promotes to the torrent (role
// change), folder torrents take other networks' copies of their inner files.
#include <QtCore/QCborValue>
#include <QtTest/QtTest>

#include "core/network_manager.h"
#include "core/search_manager.h"
#include "core/engine/download.h"
#include "engine_env.h"

using namespace mx;
using namespace mx::etest;

namespace {

QString magnetFor(const QString &id, const QString &name)
{
    return QStringLiteral("magnet:?xt=urn:btih:%1&dn=%2").arg(id, name);
}

DownloadRequest torrentReq(const QString &id, const QString &name, qint64 size, const QList<SearchSource> &extra)
{
    DownloadRequest r;
    r.name = name;
    r.size = size;
    r.hashes.btih = QByteArray::fromHex(id.toLatin1());
    r.uri = magnetFor(id, name);
    SearchSource bt;
    bt.net = Net::BitTorrent;
    bt.uri = r.uri;
    r.sources << bt << extra;
    return r;
}

SearchSource candidate(SearchSource s, const FileHashes &claim)
{
    s.extra.insert(QStringLiteral("candidate"), true);
    s.extra.insert(QStringLiteral("hashes"), claim.toVariant());
    return s;
}

QString dump(const TransferInfo &t)
{
    QStringList l;
    for (const TransferSource &s : t.sources) l << QStringLiteral("[%1|%2|%3]").arg(netShortName(s.net), s.user.name, s.statusText);
    return t.statusText + QStringLiteral(" :: ") + l.join(QLatin1Char(' '));
}

QString rowStatus(const TransferInfo &t, const QString &userName)
{
    for (const TransferSource &s : t.sources)
        if (s.user.name == userName) return s.statusText;
    return QStringLiteral("<no row>");
}

QVariantMap srcDebug(const QVariantMap &dbg, const QString &keyPart)
{
    for (const QVariant &v : dbg.value(QStringLiteral("sources")).toList())
        if (v.toMap().value(QStringLiteral("key")).toString().contains(keyPart)) return v.toMap();
    return {};
}

} // namespace

class TstEngineMerge : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { registerMetaTypes(); }
    void torrentJudgeConfirmsAndBans();
    void networkDroppedAfterFailures();
    void wasteCap();
    void completionAgreesOrReportsDisagreement();
    void partStoreDisagreementReported();
    void roleChangePlainToTorrent();
    void indexTorrentNeverJudgesAnEd2kDownload();
    void confirmedCandidatesTorrentIsAHint();
    void insideRowWithAnEd2kIdentityFinishedByEd2k();
    void torrentThatTookOverBeforeTheUpdateIsChecked_data();
    void torrentThatTookOverBeforeTheUpdateIsChecked();
    void takeoverOfAHeldTorrentUndoneWhenItsFolderIsThere();
    void hintedTorrentNotServedAsTheChosenFile();
    void banOfTheChosenJudgeKeptWhenATakeoverIsUndone();
    void fileThatWasThereBeforeKeptWhenTheTorrentIsSetAside();
    void nextTorrentWhenTheFirstIsAnotherFile();
    void folderTorrentTakesInnerFileCopies();
    void bundleFlagCorrectedByMetadata();
    void deadTorrentHandsOverToTheOtherCopy();
    void metadataAfterTheFileIsDone();   // [iss-47] round 3
};

// Judge = BitTorrent piece hashes (metadata there, no BT peer): the eD2k copy matched by name and
// size delivers; its first verified piece confirms eD2k (its ed2k hash is learned), a corrupt one is banned.
void TstEngineMerge::torrentJudgeConfirmsAndBans()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-judge"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(4 * 1024 * 1024, 501);
    const QString tid = be.makeTorrent(QStringLiteral("judge.mkv"), {{QStringLiteral("judge.mkv"), data}}, 256 * 1024);
    SourceConfig good, bad;
    good.data = bad.data = data;
    good.bytesPerSec = 2 << 20;
    bad.bytesPerSec = 4 << 20;
    bad.corruptAll = true;
    const FileHashes claim = hashesOf(data, 2);
    const SearchSource g = candidate(ed->addSource(QStringLiteral("ed2k-peer://1.0.0.1:4662"), good, QStringLiteral("goodpeer")), claim);
    const SearchSource b = candidate(ed->addSource(QStringLiteral("ed2k-peer://1.0.0.2:4662"), bad, QStringLiteral("badpeer")), claim);
    env.engineUp(&be);
    const QString id = env.engine->download(torrentReq(tid, QStringLiteral("judge.mkv"), data.size(), {g, b}));
    QTRY_VERIFY2_WITH_TIMEOUT(rowStatus(env.info(id), QStringLiteral("goodpeer")).contains(QLatin1String("checked while downloading"))
                                  || rowStatus(env.info(id), QStringLiteral("goodpeer")).contains(QLatin1String("(confirmed)")),
                              qPrintable(dump(env.info(id))), 10000);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY2(be.injectedBad.isEmpty(), "unverified data reached the file");
    const QVariantMap dbg = env.engine->debugInfo(id);
    QCOMPARE(dbg.value(QStringLiteral("judge")).toString(), QStringLiteral("BitTorrent piece hashes"));
    // the corrupt peer names the same (confirmed) hash: it is a source of this file whose data is bad,
    // struck per failed piece (banned after three), never trusted with unverified bytes
    const QVariantMap badDbg = srcDebug(dbg, QStringLiteral("badpeer"));
    QVERIFY2(badDbg.value(QStringLiteral("banned")).toBool() || badDbg.value(QStringLiteral("strikes")).toInt() > 0, qPrintable(dump(env.info(id))));
    QVERIFY(srcDebug(dbg, QStringLiteral("goodpeer")).value(QStringLiteral("trusted")).toBool());
    QVERIFY(dbg.value(QStringLiteral("piecePreverifyFailures")).toInt() >= 1);
    QVERIFY(dbg.value(QStringLiteral("candNets")).toMap().value(QStringLiteral("eD2k")).toMap().value(QStringLiteral("confirmed")).toBool());
    QCOMPARE(env.info(id).hashes.ed2k, claim.ed2k);   // the confirmed copy's hash is the file's now
}

// Three different eD2k copies, all another file: each fails one piece, then eD2k is dropped from
// this download with a status line; BitTorrent completes the file, nothing unverified is used.
void TstEngineMerge::networkDroppedAfterFailures()
{
    Env env(QStringLiteral("m-drop"));
    env.tuning.sourceRetryBaseMs = 60000;
    FakeTorrentBackend be;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    auto *kad = env.addPlugin(Net::Kad, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(6 * 1024 * 1024, 502);
    const QByteArray other = randomBytes(6 * 1024 * 1024, 503);
    const QString tid = be.makeTorrent(QStringLiteral("drop.mkv"), {{QStringLiteral("drop.mkv"), data}}, 256 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 3;
    SourceConfig wrong;
    wrong.data = other;
    wrong.bytesPerSec = 3 << 20;
    const FileHashes claim = hashesOf(other, 2);
    QList<SearchSource> cands;
    for (int i = 1; i <= 3; ++i)
        cands << candidate(ed->addSource(QStringLiteral("ed2k-peer://2.0.0.%1:4662").arg(i), wrong, QStringLiteral("ed%1").arg(i)), claim);
    cands << candidate(kad->addSource(QStringLiteral("ed2k-peer://2.0.0.9:4662"), wrong, QStringLiteral("kad1")), claim);
    env.engineUp(&be);
    const QString id = env.engine->download(torrentReq(tid, QStringLiteral("drop.mkv"), data.size(), cands));
    QTRY_VERIFY2_WITH_TIMEOUT(rowStatus(env.info(id), QStringLiteral("eD2k copy")).startsWith(QLatin1String("The eD2k copy is a different file: dropped")),
                              qPrintable(dump(env.info(id))), 30000);
    const QVariantMap c = env.engine->debugInfo(id).value(QStringLiteral("candNets")).toMap().value(QStringLiteral("eD2k")).toMap();
    QVERIFY(c.value(QStringLiteral("dropped")).toBool());
    QCOMPARE(c.value(QStringLiteral("failed")).toInt(), 3);
    // every unconfirmed copy of that network (Kad is the same eD2k copy) is banned at once
    QVERIFY(srcDebug(env.engine->debugInfo(id), QStringLiteral("kad1")).value(QStringLiteral("banned")).toBool());
    qInfo("fetched from the wrong eD2k copy before it was dropped: %lld bytes", c.value(QStringLiteral("fetched")).toLongLong());
    QVERIFY2(env.waitDone(id, 90000), qPrintable(dump(env.info(id))));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(be.injectedBad.isEmpty());
    QVERIFY(env.info(id).hashes.ed2k.isEmpty());   // the wrong hash was never learned
}

// The waste cap: one wrong copy, fast, many requests allowed: it works on at most two pieces before
// the judge answers (and is then banned / its network dropped).
void TstEngineMerge::wasteCap()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-cap"));
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(8 * 1024 * 1024, 504);
    const QByteArray other = randomBytes(8 * 1024 * 1024, 505);
    const QString tid = be.makeTorrent(QStringLiteral("cap.mkv"), {{QStringLiteral("cap.mkv"), data}}, 256 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 2;
    SourceConfig wrong;
    wrong.data = other;
    wrong.pref = 256 * 1024;
    wrong.maxPending = 8;          // could ask for 8 pieces at once without the cap
    wrong.bytesPerSec = 512 * 1024;
    const SearchSource w = candidate(gn->addSource(QStringLiteral("gnut://3.0.0.1/cap.mkv"), wrong, QStringLiteral("gnut")), hashesOf(other, 1));
    env.engineUp(&be);
    const QString id = env.engine->download(torrentReq(tid, QStringLiteral("cap.mkv"), data.size(), {w}));
    QTRY_VERIFY2_WITH_TIMEOUT(srcDebug(env.engine->debugInfo(id), QStringLiteral("|gnut")).value(QStringLiteral("banned")).toBool(),
                              qPrintable(dump(env.info(id))), 30000);
    const SourceStats *st = gn->source(QStringLiteral("gnut://3.0.0.1/cap.mkv"));
    QVERIFY(st);
    QSet<qint64> pieces;
    for (const auto &r : st->requests)
        for (qint64 p = r.first / (256 * 1024); p * 256 * 1024 < r.first + r.second; ++p) pieces.insert(p);
    qInfo("the wrong copy was asked for %lld piece(s), served %lld bytes", qint64(pieces.size()), st->served);
    QVERIFY2(pieces.size() <= 2, "more than two units in flight from an unconfirmed network");
    QVERIFY(st->served <= 2 * 256 * 1024);
    QCOMPARE(rowStatus(env.info(id), QStringLiteral("Gnutella copy")).left(42), QStringLiteral("The Gnutella copy is a different file: dro"));
}

// Completion by the judge (BitTorrent pieces); the library hashes the file: an eD2k claim that
// agrees becomes part of the identity, one that differs is reported and dropped (not published).
void TstEngineMerge::completionAgreesOrReportsDisagreement()
{
    for (int lie = 0; lie < 2; ++lie) {
        FakeTorrentBackend be;   // outlives the engine
        Env env(QStringLiteral("m-complete-%1").arg(lie), true);
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
        const QByteArray data = randomBytes(3 * 1024 * 1024 + 11, 506 + lie);
        const QString tid = be.makeTorrent(QStringLiteral("done.mkv"), {{QStringLiteral("done.mkv"), data}}, 256 * 1024);
        SourceConfig good;
        good.data = data;
        const FileHashes truth = hashesOf(data, 2);
        FileHashes claim = truth;
        if (lie) claim.ed2k = QByteArray(16, '\x42');   // the network names another hash for the same bytes
        const SearchSource s = candidate(ed->addSource(QStringLiteral("ed2k-peer://4.0.0.1:4662"), good, QStringLiteral("peer")), claim);
        env.engineUp(&be);
        const QString id = env.engine->download(torrentReq(tid, QStringLiteral("done.mkv"), data.size(), {s}));
        QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
        QCOMPARE(readFile(env.info(id).savePath), data);
        QTRY_VERIFY_WITH_TIMEOUT(!env.info(id).hashes.sha1.isEmpty(), 20000);   // the library hashed it
        const TransferInfo t = env.info(id);
        if (!lie) {
            QCOMPARE(t.hashes.ed2k, truth.ed2k);
            QVERIFY2(!t.statusText.contains(QLatin1String("not the same")), qPrintable(t.statusText));
        } else {
            QVERIFY2(t.statusText.contains(QLatin1String("the eD2k copy was not the same file")), qPrintable(t.statusText));
            QVERIFY2(t.statusText.contains(QLatin1String("BitTorrent piece hashes")), qPrintable(t.statusText));
            QCOMPARE(t.hashes.ed2k, truth.ed2k);    // the real hash replaced the wrong one
            QCOMPARE(t.state, TransferState::Completed);
        }
    }
}

// Part-file judge (eD2k part hashes from the trusted eD2k identity): a Gnutella copy delivers good
// parts but names a wrong SHA-1; the file completes by the parts, the SHA-1 disagreement is reported.
void TstEngineMerge::partStoreDisagreementReported()
{
    Env env(QStringLiteral("m-part"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(12 * 1000 * 1000, 508);
    SourceConfig slow, fast;
    slow.data = fast.data = data;
    slow.bytesPerSec = 200 * 1024;
    slow.hashSet = ed2kParts(data);
    fast.bytesPerSec = 6 << 20;
    FileHashes wrongSha1;
    wrongSha1.sha1 = QByteArray(20, '\x17');
    const SearchSource e = ed->addSource(QStringLiteral("ed2k-peer://5.0.0.1:4662"), slow, QStringLiteral("edpeer"));
    const SearchSource g = candidate(gn->addSource(QStringLiteral("gnut://5.0.0.2/f.mkv"), fast, QStringLiteral("gnutpeer")), wrongSha1);
    env.engineUp();
    DownloadRequest r;
    r.name = QStringLiteral("part.mkv");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {e, g};
    const QString id = env.engine->download(r);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const TransferInfo t = env.info(id);
    QVERIFY2(t.statusText.contains(QLatin1String("the Gnutella copy was not the same file")), qPrintable(t.statusText));
    QVERIFY2(t.statusText.contains(QLatin1String("eD2k part hashes")), qPrintable(t.statusText));
    QVERIFY(t.hashes.sha1 != wrongSha1.sha1);
}

// Started from the plain-file side (eD2k identity, part file) with a torrent matched by name and size:
// the torrent's metadata is fetched in parallel, a held piece matches → promoted, the judge becomes
// BitTorrent piece hashes and BitTorrent is confirmed.
void TstEngineMerge::roleChangePlainToTorrent()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-role"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(5 * 1000 * 1000, 509);
    const QString tid = be.makeTorrent(QStringLiteral("role.mkv"), {{QStringLiteral("role.mkv"), data}}, 128 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 2;
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 400 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k-peer://6.0.0.1:4662"), c, QStringLiteral("edpeer"));
    SearchSource bt;
    bt.net = Net::BitTorrent;
    bt.uri = magnetFor(tid, QStringLiteral("role.mkv"));
    FileHashes btClaim;
    btClaim.btih = QByteArray::fromHex(tid.toLatin1());
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("role.mkv");
    r.size = data.size();
    r.hashes = FileHashes();   // no file hash (a name and a size only, as a Soulseek row): a torrent only another party named runs only for such a download
    r.sources = {s, candidate(bt, btClaim)};
    const QString id = env.engine->download(r);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString(), QStringLiteral("torrent"), 20000);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("judge")).toString(), QStringLiteral("BitTorrent piece hashes"), 10000);
    QVERIFY(env.engine->debugInfo(id).value(QStringLiteral("candNets")).toMap().value(QStringLiteral("BitTorrent")).toMap().value(QStringLiteral("confirmed")).toBool());
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// A torrent matched by name and size (or named by another user) for a download whose identity is an eD2k hash: the
// torrent's pieces cannot be checked against the eD2k part hashes while it runs, so it never takes the download over
// (it would judge every other source with pieces of its own choosing). The eD2k copy finishes the download
void TstEngineMerge::indexTorrentNeverJudgesAnEd2kDownload()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-judge"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * 1000 * 1000, 618);
    const QString tid = be.makeTorrent(QStringLiteral("Sample Show.mkv"), {{QStringLiteral("Sample Show.mkv"), data}}, 128 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 2;
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 300 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k-peer://192.0.2.18:4662"), c, QStringLiteral("edpeer"));
    SearchSource bt;
    bt.net = Net::BitTorrent;
    bt.uri = magnetFor(tid, QStringLiteral("Sample Show.mkv"));
    FileHashes btClaim;
    btClaim.btih = QByteArray::fromHex(tid.toLatin1());
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("Sample Show.mkv");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {s, candidate(bt, btClaim)};
    const QString id = env.engine->download(r);
    QTRY_VERIFY2_WITH_TIMEOUT(dump(env.info(id)).contains(QLatin1String("Not used: nothing proves this torrent holds the file you asked for")),
                              qPrintable(dump(env.info(id))), 10000);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(!be.active.contains(tid));
    QVERIFY(env.engine->debugInfo(id).value(QStringLiteral("store")).toString() != QLatin1String("torrent"));
    QCOMPARE(env.info(id).hashes.ed2k, r.hashes.ed2k);
}

// A copy matched by name and size on the overlay names, beside the eD2k hash, a torrent (another user's word). Its data
// passes the download's own eD2k part hashes: the copy is confirmed and its eD2k hash is the download's, but the torrent
// stays a hint: it is never added to the session (no swarm a stranger chose is joined or announced to), the trackers of
// a candidate's magnet are not taken, and the download completes by its own kind
void TstEngineMerge::confirmedCandidatesTorrentIsAHint()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-candbt"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges);
    const qint64 P = 9728000;
    const QByteArray data = randomBytes(2 * P + 4321, 6271);
    SourceConfig c, o;
    c.data = o.data = data;
    c.hashSet = ed2kParts(data);
    c.bytesPerSec = 256 * 1024;
    o.bytesPerSec = 4 << 20;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k-peer://192.0.2.31:4662"), c, QStringLiteral("edpeer"));
    FileHashes claim = hashesOf(data, 2);
    claim.btih = QByteArray(20, '\x5a');   // a torrent the copy names
    const SearchSource so = candidate(ov->addSource(QStringLiteral("ovl://198.51.100.31/f"), o, QStringLiteral("ovlpeer")), claim);
    SearchSource bt;   // and a candidate's magnet with a tracker of its choosing
    bt.net = Net::BitTorrent;
    bt.uri = QStringLiteral("magnet:?xt=urn:btih:%1&dn=Sample+Show&tr=udp%3A%2F%2F198.51.100.32%3A6969").arg(QString::fromLatin1(claim.btih.toHex()));
    FileHashes btClaim;
    btClaim.btih = claim.btih;
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("Sample Show 21.mkv");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {s, so, candidate(bt, btClaim)};
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    QVERIFY2(env.waitDone(id, 90000), qPrintable(dump(env.info(id))));
    QTest::qWait(1500);   // a promotion would be asked for on the next turn
    const QVariantMap dbg = env.engine->debugInfo(id);
    const bool confirmed = dbg.value(QStringLiteral("candNets")).toMap().value(QStringLiteral("OctoMX")).toMap().value(QStringLiteral("confirmed")).toBool()
                           || ov->source(QStringLiteral("ovl://198.51.100.31/f"))->served > 0;
    qInfo("candidate's torrent: adds %d, overlay copy used %d, btih now %s, trackers %s", be.addCalls, int(confirmed),
          env.info(id).hashes.btih.toHex().constData(), qPrintable(env.engine->debugInfo(id).value(QStringLiteral("trackers")).toStringList().join(QLatin1Char(','))));
    QVERIFY(ov->source(QStringLiteral("ovl://198.51.100.31/f"))->served > 0);   // the copy was used (and confirmed by a part)
    QCOMPARE(be.addCalls, 0);
    QVERIFY(env.info(id).hashes.btih.isEmpty());
    QVERIFY(!env.engine->debugInfo(id).value(QStringLiteral("trackers")).toStringList().join(QLatin1Char(' ')).contains(QLatin1String("198.51.100.32")));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QCOMPARE(env.info(id).hashes.ed2k, r.hashes.ed2k);
}

// A torrent matched by name and size that took a download over with nothing held (the roles changed: its pieces judge,
// the identity the download started with became "the copy with the same name and size") and holds ANOTHER file: a record
// a version before the rule saved (made here with Tuning::hintTorrentTakesOver). At its next start the torrent is set
// aside for good before it runs: the download goes back to the identity it was started with (also for a record without
// "startId": the roles change wrote the chosen kinds as confirmed claims, they stay chosen), the torrent leaves the
// session, its file (made by the download) becomes the partial file, held and unverified (nothing of it served, no source
// blamed for it), and the sources of the chosen identity finish the download: an eD2k identity checks it unit by unit, a
// SHA-1 one as a whole file; nothing of another file passes
void TstEngineMerge::torrentThatTookOverBeforeTheUpdateIsChecked_data()
{
    QTest::addColumn<bool>("before618");
    QTest::addColumn<int>("kinds");
    QTest::newRow("saved by 6.18") << false << 1;
    QTest::newRow("saved before 6.18") << true << 1;
    QTest::newRow("saved before 6.18, eD2k") << true << 2;
}

void TstEngineMerge::torrentThatTookOverBeforeTheUpdateIsChecked()
{
    QFETCH(bool, before618);
    QFETCH(int, kinds);
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-swap%1-%2").arg(before618 ? 617 : 618).arg(kinds));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * 1000 * 1000, 6181);
    const QByteArray other = randomBytes(3 * 1000 * 1000, 6182);   // the torrent's file: same name and size, other bytes
    const QString tid = be.makeTorrent(QStringLiteral("swap.mkv"), {{QStringLiteral("swap.mkv"), other}}, 128 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 2;
    SourceConfig c;   // the genuine file: queued at first (the torrent takes over with nothing held), then slow
    c.data = data;
    c.queuedMs = 4000;
    c.bytesPerSec = 200 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k-peer://192.0.2.61:4662"), c, QStringLiteral("edpeer"));
    SearchSource bt;
    bt.net = Net::BitTorrent;
    bt.uri = magnetFor(tid, QStringLiteral("swap.mkv"));
    FileHashes btClaim;
    btClaim.btih = QByteArray::fromHex(tid.toLatin1());
    env.tuning.hintTorrentTakesOver = true;   // the earlier versions
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("swap.mkv");
    r.size = data.size();
    r.hashes = hashesOf(data, kinds);
    r.sources = {s, candidate(bt, btClaim)};
    const QString id = env.engine->download(r);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString(), QStringLiteral("torrent"), 20000);
    QVERIFY2(env.info(id).state != TransferState::Completed, qPrintable(dump(env.info(id))));
    QTest::qWait(1500);   // some of the other file written
    const QString torrentFile = env.info(id).savePath;
    env.engineDown(true);
    QSqlQuery q = env.db->exec(QStringLiteral("SELECT engine_state FROM downloads WHERE id=?"), {id});
    QVERIFY(q.next());
    QVariantMap st = QCborValue::fromCbor(q.value(0).toByteArray()).toVariant().toMap();
    QVERIFY(st.contains(QStringLiteral("startId")));
    if (before618) {
        st.remove(QStringLiteral("startId"));
        bool ok = false;
        env.db->exec(QStringLiteral("UPDATE downloads SET engine_state=? WHERE id=?"), {QCborValue::fromVariant(st).toCbor(), id}, &ok);
        QVERIFY(ok);
    }
    QVERIFY(be.active.contains(tid));   // the backend keeps (restores) its torrent
    // eD2k: the torrent's file whole (as a torrent that had finished writing it): it is kept as the part file's data,
    // unverified, and its eD2k part fails: nothing of the other file passes
    if (kinds == 2 && !torrentFile.isEmpty()) {
        QFile f(torrentFile);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(other) == other.size());
    }
    env.tuning.hintTorrentTakesOver = false;   // this version
    env.engineUp(&be);
    QTRY_VERIFY2_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString() != QLatin1String("torrent"),
                              qPrintable(dump(env.info(id))), 10000);
    QVERIFY2(!env.info(id).hashes.btih.size(), qPrintable(dump(env.info(id))));
    QVERIFY2(dump(env.info(id)).contains(QLatin1String("Not used: nothing proves this torrent holds the file you asked for")), qPrintable(dump(env.info(id))));
    QVERIFY2(env.waitDone(id, 90000), qPrintable(dump(env.info(id))));
    const TransferInfo t = env.info(id);
    qInfo("%s: state %d, %s", before618 ? "before 6.18" : "6.18", int(t.state), qPrintable(t.statusText));
    QCOMPARE(readFile(t.savePath), data);
    QVERIFY(!be.active.contains(tid));
    QVERIFY2(torrentFile.isEmpty() || torrentFile == t.savePath || !QFileInfo::exists(torrentFile) || readFile(torrentFile) != other.left(QFileInfo(torrentFile).size()),
             qPrintable(torrentFile));
    env.engineDown(true);
}

// A record of an earlier version: a torrent nobody proved took the download over; at the next start the backend holds that
// torrent for its folder (its drive away). Nothing is undone, renamed, made or deleted while the folder is away: the row
// waits. Once the folder is there, the takeover is undone as at any start: the torrent's file becomes the partial file
// (held, unverified), its eD2k parts judge it, and the download completes with the file the user chose
void TstEngineMerge::takeoverOfAHeldTorrentUndoneWhenItsFolderIsThere()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-swap-held"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * 1000 * 1000, 6241);
    const QByteArray other = randomBytes(3 * 1000 * 1000, 6242);
    const QString tid = be.makeTorrent(QStringLiteral("held.mkv"), {{QStringLiteral("held.mkv"), other}}, 128 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 2;
    SourceConfig c;
    c.data = data;
    c.queuedMs = 4000;
    c.bytesPerSec = 200 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k-peer://192.0.2.65:4662"), c, QStringLiteral("edpeer"));
    SearchSource bt;
    bt.net = Net::BitTorrent;
    bt.uri = magnetFor(tid, QStringLiteral("held.mkv"));
    FileHashes btClaim;
    btClaim.btih = QByteArray::fromHex(tid.toLatin1());
    env.tuning.hintTorrentTakesOver = true;   // the earlier versions
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("held.mkv");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {s, candidate(bt, btClaim)};
    const QString id = env.engine->download(r);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString(), QStringLiteral("torrent"), 20000);
    QTest::qWait(1000);
    const QString torrentFile = env.info(id).savePath;
    QVERIFY(!torrentFile.isEmpty());
    env.engineDown(true);
    QSqlQuery q = env.db->exec(QStringLiteral("SELECT engine_state FROM downloads WHERE id=?"), {id});
    QVERIFY(q.next());
    QVariantMap st = QCborValue::fromCbor(q.value(0).toByteArray()).toVariant().toMap();
    st.remove(QStringLiteral("startId"));   // saved before 6.18
    bool ok = false;
    env.db->exec(QStringLiteral("UPDATE downloads SET engine_state=? WHERE id=?"), {QCborValue::fromVariant(st).toCbor(), id}, &ok);
    QVERIFY(ok);
    {
        QFile f(torrentFile);   // the torrent's file whole, as a torrent that had written it
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(other) == other.size());
    }
    QVERIFY(be.active.contains(tid));
    be.active[tid].folderWaiting = QFileInfo(torrentFile).absolutePath();   // held: its drive away
    env.tuning.hintTorrentTakesOver = false;   // this version
    env.engineUp(&be);
    QTest::qWait(3000);
    const TransferInfo w = env.info(id);
    qInfo("while its folder is away: store \"%s\", state %d (%s); the torrent's file %s", qPrintable(env.engine->debugInfo(id).value(QStringLiteral("store")).toString()),
          int(w.state), qPrintable(w.statusText), QFileInfo::exists(torrentFile) ? "there" : "GONE");
    QVERIFY2(env.engine->debugInfo(id).value(QStringLiteral("store")).toString() != QLatin1String("part"), qPrintable(dump(w)));
    QVERIFY(be.active.contains(tid));   // not set aside yet
    QVERIFY2(QFileInfo::exists(torrentFile) && readFile(torrentFile) == other, qPrintable(torrentFile));   // not renamed, not deleted
    QVERIFY(w.state != TransferState::Completed);
    be.active[tid].folderWaiting.clear();   // the drive is back
    be.giveSnapshots();
    QTRY_VERIFY2_WITH_TIMEOUT(!be.active.contains(tid), qPrintable(dump(env.info(id))), 20000);   // set aside now
    QVERIFY2(env.waitDone(id, 90000), qPrintable(dump(env.info(id))));
    const TransferInfo t = env.info(id);
    qInfo("after the folder came back: state %d (%s)", int(t.state), qPrintable(t.statusText));
    QCOMPARE(readFile(t.savePath), data);
    env.engineDown(true);
}

// A torrent named beside a chosen file hash runs only when the user gave both (a hybrid link with a SHA-1 and a btih; a
// torrent only another party named never runs for it). Its pieces prove the torrent, not the chosen file: while it runs
// they are offered to other networks' users as the torrent's file only, never under the chosen SHA-1 (they may be another
// file's bytes). Its finished file is compared with the choice: another file is kept where it is, not shared, not seeded,
// and the download stops with the mismatch (the user's link was wrong about one of the two)
void TstEngineMerge::hintedTorrentNotServedAsTheChosenFile()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-hintserve"), true);
    const QByteArray data = randomBytes(3 * 1000 * 1000, 6183);
    const QByteArray other = randomBytes(3 * 1000 * 1000, 6184);
    const QString tid = be.makeTorrent(QStringLiteral("hint.mkv"), {{QStringLiteral("hint.mkv"), other}}, 128 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 2;
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("hint.mkv");
    r.size = data.size();
    r.hashes = hashesOf(data, 1);
    r.hashes.btih = QByteArray::fromHex(tid.toLatin1());   // the user's own link names both
    const QString id = env.engine->download(r);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString(), QStringLiteral("torrent"), 20000);
    FileHashes chosen;
    chosen.sha1 = r.hashes.sha1;
    FileHashes asTorrent;
    asTorrent.btih = r.hashes.btih;
    asTorrent.btFileIndex = 0;
    QList<QPair<qint64, qint64>> have, haveBt;
    const bool offered = QTest::qWaitFor([&] { return env.library->partialRanges(asTorrent, &haveBt) && !haveBt.isEmpty(); }, 20000);
    env.library->partialRanges(chosen, &have);
    qInfo("while the torrent runs: offered as the torrent's file %s (%lld ranges), under the chosen SHA-1 %lld ranges; state %d",
          offered ? "yes" : "no", static_cast<long long>(haveBt.size()), static_cast<long long>(have.size()), int(env.info(id).state));
    QVERIFY2(have.isEmpty(), "pieces of a torrent are offered as parts of the file the user chose before that file is compared");
    // the end check: the file is kept where it is, not shared, not seeded (the torrent paused), the download stops with the
    // mismatch; nothing deleted, no other source asked by itself
    QTRY_VERIFY2_WITH_TIMEOUT(env.info(id).statusText.contains(QLatin1String("File Mismatch: the torrent's file does not match the file you asked for")),
                              qPrintable(dump(env.info(id))), 60000);
    QTest::qWait(1000);
    const TransferInfo t = env.info(id);
    qInfo("after the end check: state %d (%s), file %s", int(t.state), qPrintable(t.statusText), qPrintable(t.savePath));
    QVERIFY2(t.state != TransferState::Completed && t.state != TransferState::Seeding, qPrintable(dump(t)));
    QVERIFY(be.active.contains(tid));
    QVERIFY2(be.active.value(tid).paused, "the torrent of a file that does not match is seeded");
    QVERIFY2(QFileInfo::exists(t.savePath) && readFile(t.savePath) == other, qPrintable(t.savePath));   // kept, not deleted
    for (const SharedFile &sf : env.library->sharedFiles()) QVERIFY2(sf.path != t.savePath, qPrintable(sf.path));
    QCOMPARE(t.hashes.sha1, r.hashes.sha1);
    env.engineDown(true);
}

// A record saved before the rule: a torrent nobody proved took the download over. Earlier, the download's own judge (eD2k
// parts) had banned a source for corrupt data; that ban is in the record. When the takeover is undone at the next start,
// the sources the torrent's pieces judged get another chance, but the ban the chosen judge made is not the torrent's:
// that source stays banned and sends nothing more
void TstEngineMerge::banOfTheChosenJudgeKeptWhenATakeoverIsUndone()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-unwind-ban"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * 1000 * 1000, 6191);
    const QByteArray other = randomBytes(3 * 1000 * 1000, 6192);
    const QString tid = be.makeTorrent(QStringLiteral("unwind.mkv"), {{QStringLiteral("unwind.mkv"), other}}, 128 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 2;
    SourceConfig c;   // the genuine file: queued at first (the torrent takes over with nothing held), then slow
    c.data = data;
    c.queuedMs = 4000;
    c.bytesPerSec = 200 * 1024;
    const SearchSource good = ed->addSource(QStringLiteral("ed2k-peer://192.0.2.63:4662"), c, QStringLiteral("edpeer"));
    SourceConfig b = c;   // banned by the eD2k judge before the takeover (as the record says): every part damaged
    b.bytesPerSec = 800 * 1024;
    for (qint64 o = 0; o < data.size(); o += 9728000 / 4) b.corrupt << qMakePair(o + 10, o + 14);
    const QString badUri = QStringLiteral("ed2k-peer://192.0.2.64:4662");
    const SearchSource bad = ed->addSource(badUri, b, QStringLiteral("badpeer"));
    SearchSource bt;
    bt.net = Net::BitTorrent;
    bt.uri = magnetFor(tid, QStringLiteral("unwind.mkv"));
    FileHashes btClaim;
    btClaim.btih = QByteArray::fromHex(tid.toLatin1());
    env.tuning.hintTorrentTakesOver = true;   // the earlier versions
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("unwind.mkv");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {good, bad, candidate(bt, btClaim)};
    const QString id = env.engine->download(r);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString(), QStringLiteral("torrent"), 20000);
    env.engineDown(true);
    const QString badKey = QString::number(int(Net::ED2K)) + QStringLiteral("|badpeer");
    QSqlQuery q = env.db->exec(QStringLiteral("SELECT engine_state FROM downloads WHERE id=?"), {id});
    QVERIFY(q.next());
    QVariantMap st = QCborValue::fromCbor(q.value(0).toByteArray()).toVariant().toMap();
    st.remove(QStringLiteral("startId"));   // saved before 6.18
    QStringList banned = st.value(QStringLiteral("banned")).toStringList();
    if (!banned.contains(badKey)) banned << badKey;
    st.insert(QStringLiteral("banned"), banned);
    bool ok = false;
    env.db->exec(QStringLiteral("UPDATE downloads SET engine_state=? WHERE id=?"), {QCborValue::fromVariant(st).toCbor(), id}, &ok);
    QVERIFY(ok);
    const qint64 servedBefore = ed->served(badUri);
    ed->onFind = {bad};   // the network names it again after the restart
    env.tuning.hintTorrentTakesOver = false;   // this version
    env.engineUp(&be);
    QTRY_VERIFY2_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString() != QLatin1String("torrent"),
                              qPrintable(dump(env.info(id))), 10000);
    const bool ended = QTest::qWaitFor([&] { return env.info(id).state == TransferState::Completed || ed->served(badUri) > servedBefore; }, 90000);
    bool stillBanned = true;   // a banned source found again is not taken in: no row of it, or a banned one
    QStringList keys;
    for (const QVariant &v : env.engine->debugInfo(id).value(QStringLiteral("sources")).toList()) {
        keys << v.toMap().value(QStringLiteral("key")).toString();
        if (keys.last() == badKey) stillBanned = v.toMap().value(QStringLiteral("banned")).toBool();
    }
    qInfo("sources after the restart: %s", qPrintable(keys.join(QLatin1Char(' '))));
    const qint64 servedAfter = ed->served(badUri) - servedBefore;
    qInfo("after the takeover was undone: ended %d (state %d), the source the eD2k judge banned: banned %d, sent %lld bytes again",
          int(ended), int(env.info(id).state), int(stillBanned), static_cast<long long>(servedAfter));
    QVERIFY2(stillBanned && servedAfter == 0, qPrintable(dump(env.info(id))));
    QVERIFY2(env.waitDone(id, 90000), qPrintable(dump(env.info(id))));
    QCOMPARE(readFile(env.info(id).savePath), data);
    env.engineDown(true);
}

// The user's link names a torrent and a SHA-1 that do not describe the same file; a file of the torrent's name was in the
// incoming folder before the download (the user's own). When the finished torrent is set aside for not being the chosen
// file, nothing deletes or replaces the file that was there before
void TstEngineMerge::fileThatWasThereBeforeKeptWhenTheTorrentIsSetAside()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-aside-pre"), true);
    const QByteArray data = randomBytes(1000 * 1000, 6193);
    const QByteArray other = randomBytes(1000 * 1000, 6194);
    const QString tid = be.makeTorrent(QStringLiteral("aside.mkv"), {{QStringLiteral("aside.mkv"), other}}, 128 * 1024);
    be.known[tid].peerPiecesPerTick = 2;
    be.known[tid].peers = 2;
    QDir().mkpath(env.root + QStringLiteral("/incoming"));
    const QString there = env.root + QStringLiteral("/incoming/aside.mkv");
    {
        QFile f(there);   // the user's file: another size than the torrent's
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(QByteArray(4321, 'u')) == 4321);
    }
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("aside.mkv");
    r.size = data.size();
    r.hashes = hashesOf(data, 1);
    r.hashes.btih = QByteArray::fromHex(tid.toLatin1());   // the user's own link names both
    const QString id = env.engine->download(r);
    const bool aside = QTest::qWaitFor([&] {
        return dump(env.info(id)).contains(QLatin1String("does not match")) || env.info(id).state == TransferState::Error
               || env.info(id).state == TransferState::Completed;
    }, 60000);
    QTest::qWait(500);
    const TransferInfo t = env.info(id);
    qInfo("set aside %d, state %d (%s); the torrent wrote to %s; the user's file %s, %lld bytes", int(aside), int(t.state), qPrintable(t.statusText),
          qPrintable(t.savePath), QFileInfo::exists(there) ? "there" : "GONE", static_cast<long long>(QFileInfo(there).size()));
    QVERIFY(aside);
    // the setting aside deletes nothing it did not make. (What the torrent wrote into that file before is the business of
    // the look at its folder when it is added (the names gate, [ask-612]), which the fake session does not have.)
    QVERIFY(QFileInfo::exists(there));
    env.engineDown(true);
}

// A file found on eD2k (its eD2k hash is the row's identity) whose BitTorrent source is derived from a folder torrent
// (the same name and size inside it, as an index row offers): the torrent is not used (nothing proves its inner file is
// this file), it stays idle, its row says why, and eD2k finishes the download
void TstEngineMerge::insideRowWithAnEd2kIdentityFinishedByEd2k()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-inside-ed2k"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray movie = randomBytes(3 * 1024 * 1024, 6185);
    const QByteArray subs = randomBytes(300 * 1024, 6186);
    const QString tid = be.makeTorrent(QStringLiteral("Sample Show Folder"),
                                       {{QStringLiteral("Sample Show.mkv"), movie}, {QStringLiteral("Sample Show.srt"), subs}}, 256 * 1024);
    be.known[tid].peerPiecesPerTick = 4;
    be.known[tid].peers = 3;
    SourceConfig c;
    c.data = movie;
    c.bytesPerSec = 400 * 1024;
    const SearchSource e = ed->addSource(QStringLiteral("ed2k-peer://192.0.2.62:4662"), c, QStringLiteral("edpeer"));
    SearchSource bt;   // the "BT (inside ...)" source of the row
    bt.net = Net::BitTorrent;
    bt.uri = magnetFor(tid, QStringLiteral("Sample Show Folder")) + QStringLiteral("&so=0");
    bt.seeds = 3;
    FileHashes inner;
    inner.btih = QByteArray::fromHex(tid.toLatin1());
    inner.btFileIndex = 0;
    bt.extra.insert(QStringLiteral("candidate"), true);
    bt.extra.insert(QStringLiteral("hashes"), inner.toVariant());
    bt.extra.insert(QStringLiteral("innerOf"), QStringLiteral("bundle"));
    bt.extra.insert(QStringLiteral("insideBundle"), QStringLiteral("Sample Show Folder"));
    bt.extra.insert(QStringLiteral("bundlePath"), QStringLiteral("Sample Show Folder/Sample Show.mkv"));
    bt.extra.insert(QStringLiteral("btFileIndex"), 0);
    bt.extra.insert(QStringLiteral("size"), movie.size());
    bt.extra.insert(QStringLiteral("fileName"), QStringLiteral("Sample Show.mkv"));
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("Sample Show.mkv");
    r.size = movie.size();
    r.hashes = hashesOf(movie, 2);
    r.sources = {e, bt};
    const QString id = env.engine->download(r);
    QTRY_VERIFY2_WITH_TIMEOUT(dump(env.info(id)).contains(QLatin1String("Not used: nothing proves this torrent holds the file you asked for")),
                              qPrintable(dump(env.info(id))), 15000);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    QCOMPARE(readFile(env.info(id).savePath), movie);
    QVERIFY(!be.active.contains(tid));   // never added: not even its file list was asked for
    QCOMPARE(env.info(id).hashes.ed2k, r.hashes.ed2k);
    QVERIFY(env.info(id).hashes.btih.isEmpty());
    QVERIFY(!env.info(id).isBundle);
}

// Two torrents matched by name and size: the first holds another file (its piece does not match our
// data, rejected), the second is tried next and promoted.
void TstEngineMerge::nextTorrentWhenTheFirstIsAnotherFile()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-next"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(5 * 1000 * 1000, 510);
    const QByteArray other = randomBytes(5 * 1000 * 1000, 511);
    const QString wrongId = be.makeTorrent(QStringLiteral("next.mkv"), {{QStringLiteral("next.mkv"), other}}, 128 * 1024);
    const QString rightId = be.makeTorrent(QStringLiteral("next.mkv "), {{QStringLiteral("next.mkv"), data}}, 128 * 1024);
    be.known[rightId].peerPiecesPerTick = 1;
    be.known[rightId].peers = 1;
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 400 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k-peer://7.0.0.1:4662"), c, QStringLiteral("edpeer"));
    auto btSource = [](const QString &tid) {
        SearchSource bt;
        bt.net = Net::BitTorrent;
        bt.uri = magnetFor(tid, QStringLiteral("next.mkv"));
        FileHashes h;
        h.btih = QByteArray::fromHex(tid.toLatin1());
        return candidate(bt, h);
    };
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("next.mkv");
    r.size = data.size();
    r.hashes = FileHashes();   // no file hash (a name and a size only, as a Soulseek row): a torrent only another party named runs only for such a download
    r.sources = {s, btSource(wrongId), btSource(rightId)};
    const QString id = env.engine->download(r);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("torrentId")).toString(), rightId, 30000);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// A folder torrent (two files): an eD2k copy of its large inner file (same name and size) serves
// that file, every block checked by the pieces; the download's identity stays the torrent's.
void TstEngineMerge::folderTorrentTakesInnerFileCopies()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-inner"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray movie = randomBytes(3 * 1024 * 1024, 512);
    const QByteArray subs = randomBytes(300 * 1024, 513);
    const QString tid = be.makeTorrent(QStringLiteral("Folder"), {{QStringLiteral("Movie.mkv"), movie}, {QStringLiteral("Subs.srt"), subs}}, 256 * 1024);
    be.known[tid].peerPiecesPerTick = 1;   // the swarm is slow; the eD2k copy helps with Movie.mkv
    be.known[tid].peers = 1;
    SourceConfig c;
    c.data = movie;
    c.bytesPerSec = 4 << 20;
    SearchSource e = candidate(ed->addSource(QStringLiteral("ed2k-peer://8.0.0.1:4662"), c, QStringLiteral("edpeer")), hashesOf(movie, 2));
    e.extra.insert(QStringLiteral("bundlePath"), QStringLiteral("Folder/Movie.mkv"));
    e.extra.insert(QStringLiteral("size"), movie.size());
    env.engineUp(&be);
    DownloadRequest r = torrentReq(tid, QStringLiteral("Folder"), 0, {e});
    const QString id = env.engine->download(r);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    const QVariantMap dbg = env.engine->debugInfo(id);
    QVERIFY2(dbg.value(QStringLiteral("verifiedByNet")).toMap().value(QStringLiteral("eD2k")).toLongLong() > 0, qPrintable(dump(env.info(id))));
    QVERIFY(srcDebug(dbg, QStringLiteral("edpeer")).value(QStringLiteral("trusted")).toBool());
    QCOMPARE(srcDebug(dbg, QStringLiteral("edpeer")).value(QStringLiteral("file")).toInt(), 0);
    QVERIFY(be.injectedBad.isEmpty());
    QVERIFY(env.info(id).hashes.ed2k.isEmpty());   // the inner file's hash is not the folder's
    QVERIFY(env.info(id).isBundle);
}

// A torrent an index flagged as a folder ("judge 2010 mkv", no file count) whose metadata shows one
// file: corrected to a plain file download (name and size of that file), so the background
// search by name and size runs for it.
void TstEngineMerge::bundleFlagCorrectedByMetadata()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-flag"));
    const QByteArray data = randomBytes(2 * 1024 * 1024, 514);
    const QString tid = be.makeTorrent(QStringLiteral("Flag.Film.2010.mkv"), {{QStringLiteral("Flag.Film.2010.mkv"), data}}, 256 * 1024);
    env.engineUp(&be);
    DownloadRequest r = torrentReq(tid, QStringLiteral("Flag Film 2010 mkv"), data.size() + 5, {});
    const QString id = env.engine->download(r);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString() == QLatin1String("torrent"), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).name == QLatin1String("Flag.Film.2010.mkv"), 10000);
    const TransferInfo t = env.info(id);
    QVERIFY(!t.isBundle);
    QCOMPARE(t.size, qint64(data.size()));
}

// The owner's case: a torrent from an index (no peer ever gives its file list) merged with a Kad
// keyword hit (no address, its eD2k hash only). The hash is asked for at once; when the metadata
// times out the roles change: the eD2k copy's hashes judge the part file and it completes from Kad.
void TstEngineMerge::deadTorrentHandsOverToTheOtherCopy()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("m-dead"));
    env.settings.setValue(QString(keys::transfers::MetadataTimeoutSec), 1);
    auto *kad = env.addPlugin(Net::Kad, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * 1000 * 1000, 515);
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 2 << 20;
    const FileHashes claim = hashesOf(data, 2);
    // findSources by that eD2k hash names a peer (Kad source search)
    kad->findFilter = [claim](const FileHashes &h) { return h.ed2k == claim.ed2k; };
    kad->onFind = {kad->addSource(QStringLiteral("ed2k-peer://9.0.0.1:4662"), c, QStringLiteral("kadpeer"))};
    SearchSource placeholder;   // a Kad keyword result: the file's hash, no peer
    placeholder.net = Net::Kad;
    placeholder.uri = QStringLiteral("ed2k://|file|Dead.Film.2010.mkv|%1|%2|/").arg(data.size()).arg(QString::fromLatin1(claim.ed2k.toHex()));
    placeholder.peers = 1;
    env.engineUp(&be);
    const QString unknownTorrent = QStringLiteral("00112233445566778899aabbccddeeff00112233");   // nobody has it
    const QString id = env.engine->download(torrentReq(unknownTorrent, QStringLiteral("Dead Film 2010 mkv"), data.size(), {candidate(placeholder, claim)}));
    QTRY_VERIFY2_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString() == QLatin1String("part"),
                              qPrintable(dump(env.info(id))), 15000);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QCOMPARE(env.info(id).hashes.ed2k, claim.ed2k);
}

// [iss-47] round 3 (found by the parent torrent tests, tst_engine_widen): the other networks finish the file before the
// metadata of a torrent that may hold it comes. That torrent was checked against the part file, which had gone to its
// place by then: nothing read, "does not match", and BitTorrent was dropped as "a different file". Now it is checked
// against the finished file: the same file keeps the torrent as its own (info-hash and file index), another file is
// rejected as before.
void TstEngineMerge::metadataAfterTheFileIsDone()
{
    FakeTorrentBackend be;   // outlives the engine
    be.metadataDelayMs = 3600 * 1000;   // the swarm sends its metadata only when the test says so
    Env env(QStringLiteral("m-late"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * 1000 * 1000, 520);
    const QByteArray other = randomBytes(3 * 1000 * 1000, 521);
    const QString same = be.makeTorrent(QStringLiteral("late.mkv"), {{QStringLiteral("late.mkv"), data}}, 128 * 1024);
    const QString wrong = be.makeTorrent(QStringLiteral("later.mkv"), {{QStringLiteral("later.mkv"), other}}, 128 * 1024);
    env.engineUp(&be);
    auto run = [&](const QString &tid, const QString &name, quint32 port, const QByteArray &data) {
        SourceConfig c;
        c.data = data;
        const SearchSource s = ed->addSource(QStringLiteral("ed2k-peer://8.0.0.%1:4662").arg(port), c, QStringLiteral("edpeer%1").arg(port));
        SearchSource bt;
        bt.net = Net::BitTorrent;
        bt.uri = magnetFor(tid, name);
        FileHashes claim;
        claim.btih = QByteArray::fromHex(tid.toLatin1());
        DownloadRequest r;
        r.name = name;
        r.size = data.size();
        r.hashes = FileHashes();   // no file hash (a name and a size only, as a Soulseek row): a torrent only another party named runs only for such a download
        r.sources = {s, candidate(bt, claim)};
        return env.engine->download(r);
    };
    auto btNet = [&](const QString &id) {
        return env.engine->debugInfo(id).value(QStringLiteral("candNets")).toMap().value(QStringLiteral("BitTorrent")).toMap();
    };
    auto btih = [&](const QString &id) { return QString::fromLatin1(env.engine->downloadObject(id)->hashes().btih.toHex()); };

    // the same file
    const QString id = run(same, QStringLiteral("late.mkv"), 1, data);
    QTRY_VERIFY_WITH_TIMEOUT(be.active.contains(same), 10000);   // its metadata is asked for
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    QVERIFY(be.active.contains(same));
    be.giveMetadata(same);
    QTRY_VERIFY2_WITH_TIMEOUT(!be.active.contains(same), qPrintable(dump(env.info(id))), 10000);   // its metadata download ends
    QVERIFY2(!btNet(id).value(QStringLiteral("dropped")).toBool(), qPrintable(dump(env.info(id))));
    QVERIFY(btNet(id).value(QStringLiteral("confirmed")).toBool());
    QCOMPARE(btih(id), same);
    QCOMPARE(env.info(id).state, TransferState::Completed);
    QCOMPARE(readFile(env.info(id).savePath), data);

    // another file with that name and size: rejected, as while it downloads
    const QByteArray mine = randomBytes(3 * 1000 * 1000, 522);   // a file of its own
    const QString id2 = run(wrong, QStringLiteral("later.mkv"), 2, mine);
    QTRY_VERIFY_WITH_TIMEOUT(be.active.contains(wrong), 10000);
    QVERIFY2(env.waitDone(id2, 60000), qPrintable(dump(env.info(id2))));
    be.giveMetadata(wrong);
    QTRY_VERIFY_WITH_TIMEOUT(!be.active.contains(wrong), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(btNet(id2).value(QStringLiteral("dropped")).toBool(), 5000);
    QVERIFY(btih(id2).isEmpty());
    QCOMPARE(env.info(id2).state, TransferState::Completed);
    QCOMPARE(readFile(env.info(id2).savePath), mine);
}

QTEST_GUILESS_MAIN(TstEngineMerge)
#include "tst_engine_merge.moc"
