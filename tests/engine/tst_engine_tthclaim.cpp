// SPDX-License-Identifier: GPL-3.0-or-later
// A tiger tree root that came with a download's SHA-1 from one Gnutella servent only is that servent's word: the tree
// it sends (whose root is that claim) may describe another file, or nothing at all. While nobody else names the root:
//  * a block that fails against the tree costs no source a strike or a ban (the tree may be the liar);
//  * a block the tree "verifies" is not offered to other users under the file's hashes;
//  * the whole file decides at the end: a SHA-1 match with another tiger root drops the root, not the file.
// A root a second servent names judges as before: a source that sends damaged blocks is struck.
#include <QtCore/QElapsedTimer>
#include <QtCore/QMutex>
#include <QtTest/QTest>

#include "core/dao.h"
#include "engine_env.h"
#include "mxhash/tiger_tree.h"

using namespace mx;
using namespace mx::etest;

namespace {

constexpr qint64 kUnit = 64 * 1024;

DownloadRequest req(const QString &name, const QByteArray &data, const FileHashes &h, const QList<SearchSource> &src)
{
    DownloadRequest r;
    r.name = name;
    r.size = data.size();
    r.hashes = h;
    r.sources = src;
    return r;
}

QString dump(const TransferInfo &t)
{
    QStringList l;
    for (const TransferSource &s : t.sources) l << QStringLiteral("[%1|%2|%3]").arg(netShortName(s.net), s.user.name, s.statusText);
    return t.statusText + QStringLiteral(" :: ") + l.join(QLatin1Char(' '));
}

QList<QByteArray> tthLeaves(const QByteArray &data, qint64 unit)
{
    hash::TigerTree t;
    t.update(data);
    t.finish();
    return t.levelForUnit(unit);
}

QByteArray tthRoot(const QByteArray &data)
{
    hash::TigerTree t;
    t.update(data);
    return t.finish();
}

QList<QByteArray> madeUpLeaves(qint64 size, qint64 unit, quint32 seed)
{
    QList<QByteArray> l;
    QRandomGenerator g(seed);
    for (qint64 i = 0; i < (size + unit - 1) / unit; ++i) {
        QByteArray h(24, Qt::Uninitialized);
        for (char &c : h) c = char(g.bounded(256));
        l << h;
    }
    return l;
}

struct SourceFacts {
    bool banned = false;
    int strikes = 0;
    QString why;
    // a ban for a claim the finished file disproves is the end check's word, not the tree's
    bool bannedOnTree() const { return banned && !why.contains(QLatin1String("claimed hashes the file does not have")); }
};

QHash<QString, SourceFacts> sourceFacts(Env &env, const QString &id)
{
    QHash<QString, SourceFacts> out;
    for (const QVariant &v : env.engine->debugInfo(id).value(QStringLiteral("sources")).toList()) {
        const QVariantMap m = v.toMap();
        const QString key = m.value(QStringLiteral("key")).toString();
        const QString who = key.mid(key.lastIndexOf(QLatin1Char('|')) + 1);
        out.insert(who, {m.value(QStringLiteral("banned")).toBool(), m.value(QStringLiteral("strikes")).toInt(), m.value(QStringLiteral("why")).toString()});
    }
    return out;
}

// the lines the program logs while it lives (a verdict of the end check)
struct LogSeen {
    static QStringList &lines()
    {
        static QStringList l;
        return l;
    }
    static QtMessageHandler &previous()
    {
        static QtMessageHandler p = nullptr;
        return p;
    }
    static QMutex &mutex()
    {
        static QMutex m;
        return m;
    }
    static void handler(QtMsgType type, const QMessageLogContext &context, const QString &text)
    {
        {
            QMutexLocker l(&mutex());
            lines() << text;
        }
        if (QtMessageHandler p = previous()) p(type, context, text);
    }
    LogSeen()
    {
        QMutexLocker l(&mutex());
        lines().clear();
        previous() = qInstallMessageHandler(&LogSeen::handler);
    }
    ~LogSeen() { qInstallMessageHandler(previous()); }
    static bool any(const char *s)
    {
        QMutexLocker l(&mutex());
        for (const QString &l : std::as_const(lines())) if (l.contains(QLatin1String(s))) return true;
        return false;
    }
};

// the tiger tree root is still a claim (no whole-file check has decided it yet)
bool claimOn(Env &env, const QString &id)
{
    return env.engine->debugInfo(id).value(QStringLiteral("tthClaim")).toBool();
}

} // namespace

class TstEngineTthClaim : public QObject {
    Q_OBJECT
private slots:
    void claimedTreeOfMadeUpLeaves();
    void claimedTreeOfAnotherFile_data();
    void claimedTreeOfAnotherFile();
    void trueRootStillFindsTheBadSender_data();
    void trueRootStillFindsTheBadSender();
    void rootOfOneHitInAMergedRow();
    void claimedRootNotSecondedByWhatNamedNoOtherRoot_data();
    void claimedRootNotSecondedByWhatNamedNoOtherRoot();
    void serventThatNamedNoRootNotStruckForIt_data();
    void serventThatNamedNoRootNotStruckForIt();
    void forgedHitNamesAnHonestServent_data();
    void forgedHitNamesAnHonestServent();
    void falseTreeOverASharedPrefix();
    void rootTheFileDisprovedNotTrustedWhenTheRowComesAgain_data();
    void rootTheFileDisprovedNotTrustedWhenTheRowComesAgain();
    void rootInATorrentSourcesMagnetIsNotTrusted();
    void rootOfAConfirmedCandidateIsAClaim();
    void claimedRootNotOfferedWithTheVerifiedParts_data();
    void claimedRootNotOfferedWithTheVerifiedParts();
    void rootLearnedByATorrentsDownloadIsAClaim();
    void requestJoinsARunningTorrentsRow();   // [btfix11-618]
    void restartMakesNoLearnedHashTheUsersOwn();
    void restartKeepsAClaimAClaim();
    void confirmedCandidatesHashJudgesWhatIsOfferedUnderTheChosenHashes();
    void learnedSetJudgesOnlyProvisionally_data();
    void learnedSetJudgesOnlyProvisionally();
    void finishedFileNamesOnlyWhatItsReadComputed_data();
    void finishedFileNamesOnlyWhatItsReadComputed();
    void downloadLinkDoesNotMakeALearnedHashOwn();
};

// One servent names the file's SHA-1 with a made-up tiger root and sends a tree that fits it; its bytes and those of a
// second servent (SHA-1 only) are the genuine file. No block passes the tree: nobody is struck or banned on its word, the
// tree goes after its second failure and the SHA-1 of the whole file completes the download with the root dropped
void TstEngineTthClaim::claimedTreeOfMadeUpLeaves()
{
    Env env(QStringLiteral("tthclaim-madeup"), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6201);
    const QList<QByteArray> lie = madeUpLeaves(data.size(), kUnit, 6202);
    const QByteArray lieRoot = hash::TigerTree::rootFromLevel(lie);
    FileHashes said = hashesOf(data, 1);
    said.tth = lieRoot;
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 512 * 1024;
    SearchSource first = gn->addSource(QStringLiteral("gnut://192.0.2.71/f"), c, QStringLiteral("first"));
    first.extra.insert(QStringLiteral("hashes"), said.toVariant());   // what its query hit said
    gn->onFind = {gn->addSource(QStringLiteral("gnut://198.51.100.72/f"), c, QStringLiteral("second"))};   // a SHA-1 only hit
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 01.bin"), data, said, {first}));
    QVERIFY(!id.isEmpty());
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, lie);   // its THEX tree, root = the claim
    FileHashes bySha1, byTth;
    bySha1.sha1 = said.sha1;
    byTth.tth = lieRoot;
    int maxStrikes = 0, bannedWhileRunning = 0;
    qint64 offered = 0;
    const bool done = QTest::qWaitFor([&] {
        if (env.info(id).state == TransferState::Completed) return true;
        for (const SourceFacts &f : sourceFacts(env, id)) {
            maxStrikes = qMax(maxStrikes, f.strikes);
            bannedWhileRunning += f.bannedOnTree() ? 1 : 0;
        }
        for (const FileHashes &k : {bySha1, byTth}) {
            QList<QPair<qint64, qint64>> have;
            if (env.library->partialRanges(k, &have)) for (const auto &r : have) offered += r.second - r.first;
        }
        return false;
    }, 60000);
    const TransferInfo t = env.info(id);
    const QVariantMap dbg = env.engine->debugInfo(id);
    const QHash<QString, SourceFacts> facts = sourceFacts(env, id);
    for (auto it = facts.cbegin(); it != facts.cend(); ++it)
        qInfo("  source %s: strikes %d, banned %d (%s)", qPrintable(it.key()), it->strikes, int(it->banned), qPrintable(it->why));
    qInfo("made-up tree: done %d, unit failures %d, most strikes while running %d, bans while running %d, bytes offered %lld; tth now %s",
          int(done), dbg.value(QStringLiteral("unitFailures")).toInt(), maxStrikes, bannedWhileRunning, static_cast<long long>(offered),
          t.hashes.tth.toHex().constData());
    QVERIFY2(done, qPrintable(dump(t)));
    QCOMPARE(readFile(t.savePath), data);
    QCOMPARE(maxStrikes, 0);
    QCOMPARE(bannedWhileRunning, 0);
    QCOMPARE(offered, qint64(0));
    QVERIFY(t.hashes.tth != lieRoot);
    QCOMPARE(t.hashes.sha1, said.sha1);
    QVERIFY(!sourceFacts(env, id).value(QStringLiteral("second")).banned);
}

// One servent names the file's SHA-1 with the tiger root of ANOTHER file of the same size, sends that file's tree and
// that file's bytes: its blocks pass the tree. They are not offered to other users under the file's hashes while only it
// vouches for the tree, the genuine servent (SHA-1 only) is never struck while the tree is a claim and never banned (the
// first whole-file failure after the tree is dropped blames nobody; the next follows the ordinary rule, which strikes
// every sender of the bytes in the file), and the download ends with the file the SHA-1 names. Three timings of the genuine servent: fast (a block of it
// fails the tree, the claimant's copy of that block passes it), slow (two of its blocks fail, the tree is dropped while
// the other file's blocks are held), and found only after the claimant has sent every block
void TstEngineTthClaim::claimedTreeOfAnotherFile_data()
{
    QTest::addColumn<int>("genuineBps");
    QTest::addColumn<int>("findDelayMs");
    QTest::newRow("genuine servent fast") << 256 * 1024 << 10;
    QTest::newRow("genuine servent slow") << 32 * 1024 << 10;   // two of its blocks before the claimant ends; then alone
    QTest::newRow("genuine servent found late") << 256 * 1024 << 15000;
}

void TstEngineTthClaim::claimedTreeOfAnotherFile()
{
    QFETCH(int, genuineBps);
    QFETCH(int, findDelayMs);
    Env env(QStringLiteral("tthclaim-other"), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6203);
    const QByteArray other = randomBytes(40 * kUnit + 100, 6204);
    FileHashes said = hashesOf(data, 1);
    said.tth = tthRoot(other);
    SourceConfig liar;
    liar.data = other;
    liar.bytesPerSec = 1 << 20;
    SourceConfig genuine;
    genuine.data = data;
    genuine.bytesPerSec = genuineBps;
    SearchSource first = gn->addSource(QStringLiteral("gnut://192.0.2.73/f"), liar, QStringLiteral("first"));
    first.extra.insert(QStringLiteral("hashes"), said.toVariant());
    gn->onFind = {gn->addSource(QStringLiteral("gnut://198.51.100.74/f"), genuine, QStringLiteral("second"))};
    gn->findDelayMs = findDelayMs;
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 02.bin"), data, said, {first}));
    QVERIFY(!id.isEmpty());
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tthLeaves(other, kUnit));
    FileHashes bySha1, byTth;
    bySha1.sha1 = said.sha1;
    byTth.tth = said.tth;
    int secondStrikes = 0;
    bool secondBanned = false;
    qint64 offered = 0;
    QElapsedTimer since;
    since.start();
    const bool ended = QTest::qWaitFor([&] {
        const TransferState st = env.info(id).state;
        if (st == TransferState::Completed) return true;
        // every source known so far banned ("every source sent bad data"): a source found later revives it
        if ((st == TransferState::Error || st == TransferState::Paused) && since.elapsed() > findDelayMs + 3000) return true;
        const SourceFacts f = sourceFacts(env, id).value(QStringLiteral("second"));
        if (claimOn(env, id)) secondStrikes = qMax(secondStrikes, f.strikes);
        secondBanned |= f.bannedOnTree();
        for (const FileHashes &k : {bySha1, byTth}) {
            QList<QPair<qint64, qint64>> have;
            if (env.library->partialRanges(k, &have)) for (const auto &r : have) offered += r.second - r.first;
        }
        return secondBanned;   // the fault shows: no need to wait for the end
    }, 150000);
    const TransferInfo t = env.info(id);
    const QHash<QString, SourceFacts> facts = sourceFacts(env, id);
    for (auto it = facts.cbegin(); it != facts.cend(); ++it)
        qInfo("  source %s: strikes %d, banned %d (%s)", qPrintable(it.key()), it->strikes, int(it->banned), qPrintable(it->why));
    qInfo("tree of another file: ended %d, state %d (%s), strikes of the genuine servent while the tree was a claim %d, banned %d, bytes offered %lld",
          int(ended), int(t.state), qPrintable(t.statusText), secondStrikes, int(secondBanned), static_cast<long long>(offered));
    QCOMPARE(offered, qint64(0));
    QVERIFY2(t.state == TransferState::Completed && secondStrikes == 0 && !secondBanned, qPrintable(dump(t)));
    QCOMPARE(readFile(t.savePath), data);
}

// A true tiger root, a sender of damaged blocks. Named by Gnutella servents (two of them here: naming it twice gains
// nothing), the root stays a claim for the whole download: nothing is offered to other users before the whole file
// matched the SHA-1, nobody is struck while it runs; a block that fails the tree is fetched again from another source
// and a sender whose blocks failed it three times is kept out a while. Once the file matches the SHA-1 and the root, the
// damaging sender is struck. The control: the same root from the user's own link (no Gnutella hit in the request) judges
// at once, as before. The figures printed are the price of the claim
void TstEngineTthClaim::trueRootStillFindsTheBadSender_data()
{
    QTest::addColumn<bool>("claimed");
    QTest::newRow("root named by Gnutella servents") << true;
    QTest::newRow("root from the user's own link") << false;
}

void TstEngineTthClaim::trueRootStillFindsTheBadSender()
{
    QFETCH(bool, claimed);
    Env env(QStringLiteral("tthclaim-true-%1").arg(claimed ? 1 : 0), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6205);
    FileHashes said = hashesOf(data, 1);
    said.tth = tthRoot(data);
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 128 * 1024;
    SourceConfig bad = c;
    bad.bytesPerSec = 512 * 1024;
    for (qint64 u = 0; u < 40; u += 2) bad.corrupt << qMakePair(u * kUnit + 100, u * kUnit + 104);
    SearchSource first = gn->addSource(QStringLiteral("gnut://192.0.2.75/f"), c, QStringLiteral("first"));
    first.extra.insert(QStringLiteral("hashes"), said.toVariant());
    SearchSource second = gn->addSource(QStringLiteral("gnut://198.51.100.76/f"), c, QStringLiteral("second"));
    second.extra.insert(QStringLiteral("hashes"), said.toVariant());   // names the same root
    SearchSource third = gn->addSource(QStringLiteral("gnut://198.51.100.77/f"), bad, QStringLiteral("third"));
    gn->onFind = claimed ? QList<SearchSource>{second, third} : QList<SearchSource>{first, second, third};
    env.engineUp();
    QElapsedTimer t0;
    t0.start();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 03.bin"), data, said, claimed ? QList<SearchSource>{first} : QList<SearchSource>{}));
    QVERIFY(!id.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(sourceFacts(env, id).contains(QStringLiteral("second")), 10000);
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tthLeaves(data, kUnit));
    FileHashes chosen;
    chosen.sha1 = said.sha1;
    int thirdStrikesRunning = 0;
    qint64 offered = 0, firstStrikeMs = -1;
    const bool done = QTest::qWaitFor([&] {
        const bool complete = env.info(id).state == TransferState::Completed;
        if (complete) return true;
        if (env.info(id).state == TransferState::Verifying) return false;   // the end check proves the tree: its strikes come then
        const SourceFacts f = sourceFacts(env, id).value(QStringLiteral("third"));
        thirdStrikesRunning = qMax(thirdStrikesRunning, f.strikes + (f.banned ? 100 : 0));
        if (firstStrikeMs < 0 && (f.strikes > 0 || f.banned)) firstStrikeMs = t0.elapsed();
        QList<QPair<qint64, qint64>> have;
        if (env.library->partialRanges(chosen, &have)) for (const auto &r : have) offered = qMax(offered, r.second - r.first);
        return false;
    }, 120000);
    const qint64 tookMs = t0.elapsed();
    const TransferInfo t = env.info(id);
    const SourceFacts after = sourceFacts(env, id).value(QStringLiteral("third"));
    const QVariantMap dbg = env.engine->debugInfo(id);
    qInfo("%s: done %d in %lld ms, unit failures %lld, damaging source struck while running %d (first at %lld ms), "
          "after the end: strikes %d banned %d; largest range offered while running %lld",
          claimed ? "claimed root" : "root of the user's link", int(done), static_cast<long long>(tookMs),
          dbg.value(QStringLiteral("unitFailures")).toLongLong(), thirdStrikesRunning, static_cast<long long>(firstStrikeMs),
          after.strikes, int(after.banned), static_cast<long long>(offered));
    QVERIFY2(done, qPrintable(dump(t)));
    QCOMPARE(readFile(t.savePath), data);
    QCOMPARE(t.hashes.tth, said.tth);
    if (claimed) {
        QCOMPARE(offered, qint64(0));            // nothing servable before the SHA-1 matched
        QCOMPARE(thirdStrikesRunning, 0);         // nobody struck on the claim's word
        QVERIFY2(after.strikes > 0 || after.banned, "the damaging source was not struck once the file proved the tree");
    } else {
        QVERIFY2(thirdStrikesRunning > 0, "the tree of the user's link did not judge the damaged blocks");
        QVERIFY2(offered > 0, "no block the tree verified was offered");
    }
}

// A result row merged from two servents' hits: one hit named the SHA-1 with a made-up tiger root, the other the SHA-1
// only (each source carries what its own hit said). The root is still a claim: the genuine blocks that fail the made-up
// tree cost nobody anything, through the end check too (the file matches its SHA-1, not the root: nobody is blamed for
// naming a root), and the file completes
void TstEngineTthClaim::rootOfOneHitInAMergedRow()
{
    Env env(QStringLiteral("tthclaim-merged"), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6207);
    const QList<QByteArray> lie = madeUpLeaves(data.size(), kUnit, 6208);
    FileHashes said = hashesOf(data, 1);
    said.tth = hash::TigerTree::rootFromLevel(lie);
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 512 * 1024;
    SearchSource first = gn->addSource(QStringLiteral("gnut://192.0.2.78/f"), c, QStringLiteral("first"));
    first.extra.insert(QStringLiteral("hashes"), said.toVariant());
    const SearchSource second = gn->addSource(QStringLiteral("gnut://198.51.100.79/f"), c, QStringLiteral("second"));   // SHA-1 only
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 04.bin"), data, said, {first, second}));
    QVERIFY(!id.isEmpty());
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, lie);
    int maxStrikes = 0, bans = 0;
    const bool done = QTest::qWaitFor([&] {
        const TransferState st = env.info(id).state;
        if (st == TransferState::Completed || st == TransferState::Error || st == TransferState::Paused) return true;
        for (const SourceFacts &f : sourceFacts(env, id)) {
            maxStrikes = qMax(maxStrikes, f.strikes);
            bans += f.bannedOnTree() ? 1 : 0;
        }
        return maxStrikes > 0 || bans > 0;
    }, 60000);
    const TransferInfo t = env.info(id);
    qInfo("root of one hit in a merged row: ended %d, state %d (%s), most strikes %d, bans %d",
          int(done), int(t.state), qPrintable(t.statusText), maxStrikes, bans);
    QVERIFY2(maxStrikes == 0 && bans == 0, qPrintable(dump(t)));
    QTRY_VERIFY2_WITH_TIMEOUT(env.info(id).state == TransferState::Completed, qPrintable(dump(env.info(id))), 60000);
    QCOMPARE(readFile(env.info(id).savePath), data);
    for (const SourceFacts &f : sourceFacts(env, id)) QVERIFY2(f.strikes == 0 && !f.banned, qPrintable(f.why));
}

// The tiger root of ANOTHER file, its tree and its bytes come from one party; the genuine file's sources name the SHA-1
// only. What does not show a second, independent party naming the root must not lift the claim:
//  * "one host, two hits": the same address answers twice under two servent ids (an id a query hit declares itself);
//  * "a source of another network": a source of the request on another network that named no tiger root at all;
//  * "two servents": a second host names the same root (a root named by Gnutella servents only, however many, is a claim).
// Either way the genuine sources must not be struck while the tree is a claim nor ever banned, no block it "verified" may be offered to
// other users under the file's hashes, and the file the SHA-1 names must complete
void TstEngineTthClaim::claimedRootNotSecondedByWhatNamedNoOtherRoot_data()
{
    QTest::addColumn<int>("variant");
    QTest::newRow("one host, two hits") << 0;
    QTest::newRow("a source of another network") << 1;
    QTest::newRow("two servents") << 2;
}

void TstEngineTthClaim::claimedRootNotSecondedByWhatNamedNoOtherRoot()
{
    QFETCH(int, variant);
    Env env(QStringLiteral("tthclaim-seconded-%1").arg(variant), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6209);
    const QByteArray other = randomBytes(40 * kUnit + 100, 6210);
    FileHashes said = hashesOf(data, 1);
    said.tth = tthRoot(other);
    SourceConfig liar;
    liar.data = other;
    liar.bytesPerSec = 1 << 20;
    SourceConfig genuine;
    genuine.data = data;
    genuine.bytesPerSec = 256 * 1024;
    QList<SearchSource> request;
    SearchSource first = gn->addSource(QStringLiteral("gnut://192.0.2.81/f"), liar, QStringLiteral("liar-a"));
    first.user.address = QStringLiteral("192.0.2.81:6346");
    first.extra.insert(QStringLiteral("hashes"), said.toVariant());
    request << first;
    if (variant == 0) {
        SearchSource again = gn->addSource(QStringLiteral("gnut://192.0.2.81/g"), liar, QStringLiteral("liar-b"));
        again.user.address = QStringLiteral("192.0.2.81:6346");   // the same host
        again.extra.insert(QStringLiteral("hashes"), said.toVariant());
        request << again;
    } else if (variant == 2) {
        SearchSource two = gn->addSource(QStringLiteral("gnut://198.51.100.84/f"), liar, QStringLiteral("liar-c"));   // another host, the same lie
        two.extra.insert(QStringLiteral("hashes"), said.toVariant());
        request << two;
    } else {
        SourceConfig slow = genuine;   // an honest library's source: the SHA-1 only, no word on any tiger root
        slow.bytesPerSec = 32 * 1024;
        request << ov->addSource(QStringLiteral("overlay-peer://203.0.113.82/f"), slow, QStringLiteral("library"));
    }
    gn->onFind = {gn->addSource(QStringLiteral("gnut://198.51.100.83/f"), genuine, QStringLiteral("second"))};   // a SHA-1 only hit
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 05.bin"), data, said, request));
    QVERIFY(!id.isEmpty());
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tthLeaves(other, kUnit));
    FileHashes bySha1, byTth;
    bySha1.sha1 = said.sha1;
    byTth.tth = said.tth;
    int genuineStrikes = 0;
    bool genuineBanned = false;
    qint64 offered = 0;
    QElapsedTimer since;
    since.start();
    const bool ended = QTest::qWaitFor([&] {
        const TransferState st = env.info(id).state;
        if (st == TransferState::Completed) return true;
        if ((st == TransferState::Error || st == TransferState::Paused) && since.elapsed() > 5000) return true;
        const QHash<QString, SourceFacts> f = sourceFacts(env, id);
        for (const QString &who : {QStringLiteral("second"), QStringLiteral("library")}) {
            if (claimOn(env, id)) genuineStrikes = qMax(genuineStrikes, f.value(who).strikes);   // the ordinary rule's come after
            genuineBanned |= f.value(who).bannedOnTree();
        }
        for (const FileHashes &k : {bySha1, byTth}) {
            QList<QPair<qint64, qint64>> have;
            if (env.library->partialRanges(k, &have)) for (const auto &r : have) offered = qMax(offered, r.second - r.first);
        }
        return false;
    }, 120000);
    const TransferInfo t = env.info(id);
    const QHash<QString, SourceFacts> facts = sourceFacts(env, id);
    for (auto it = facts.cbegin(); it != facts.cend(); ++it)
        qInfo("  source %s: strikes %d, banned %d (%s)", qPrintable(it.key()), it->strikes, int(it->banned), qPrintable(it->why));
    qInfo("root seconded by %s: ended %d, state %d (%s), most strikes of a genuine source %d, banned %d, largest range offered %lld",
          variant == 0 ? "a second hit of the same host" : variant == 1 ? "a source of another network" : "a second servent", int(ended), int(t.state), qPrintable(t.statusText),
          genuineStrikes, int(genuineBanned), static_cast<long long>(offered));
    const bool safe = genuineStrikes == 0 && !genuineBanned && offered == 0 && t.state == TransferState::Completed;
    QVERIFY2(safe, qPrintable(QStringLiteral("strikes %1, banned %2, offered %3; %4").arg(genuineStrikes).arg(int(genuineBanned)).arg(offered).arg(dump(t))));
    QCOMPARE(readFile(t.savePath), data);
}

// A result row merged from two hits: one names the SHA-1 with a false tiger root, the other (a genuine servent) the
// SHA-1 only. Naming a root is never punished, bytes are: the genuine servent, whose bytes are right, is never struck
// or banned, whichever way the end check finds the root:
//  * "made-up root": the file matches its SHA-1, the root does not (the root is dropped, nobody blamed);
//  * "root of another file": the claimant sends that file's tree and bytes, every block passes the tree, the file does
//    not match the SHA-1 (the tree is dropped, that round blames nobody; the ordinary rule after it may strike the genuine
//    servent once, if its bytes are in a failed file again, but never bans it, and the download completes)
void TstEngineTthClaim::serventThatNamedNoRootNotStruckForIt_data()
{
    QTest::addColumn<bool>("otherFile");
    QTest::newRow("made-up root") << false;
    QTest::newRow("root of another file") << true;
}

void TstEngineTthClaim::serventThatNamedNoRootNotStruckForIt()
{
    QFETCH(bool, otherFile);
    Env env(QStringLiteral("tthclaim-noroot-%1").arg(otherFile ? 1 : 0), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6211);
    const QByteArray other = randomBytes(40 * kUnit + 100, 6212);
    const QList<QByteArray> lie = otherFile ? tthLeaves(other, kUnit) : madeUpLeaves(data.size(), kUnit, 6213);
    FileHashes said = hashesOf(data, 1);
    said.tth = hash::TigerTree::rootFromLevel(lie);
    SourceConfig claimant;
    claimant.data = otherFile ? other : data;
    claimant.bytesPerSec = 1 << 20;
    SourceConfig genuine;
    genuine.data = data;
    genuine.bytesPerSec = 256 * 1024;
    SearchSource first = gn->addSource(QStringLiteral("gnut://192.0.2.84/f"), claimant, QStringLiteral("claimant"));
    first.extra.insert(QStringLiteral("hashes"), said.toVariant());
    const SearchSource second = gn->addSource(QStringLiteral("gnut://198.51.100.85/f"), genuine, QStringLiteral("genuine"));   // SHA-1 only hit
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 06.bin"), data, said, {first, second}));
    QVERIFY(!id.isEmpty());
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, lie);
    SourceFacts g;
    int claimStrikes = 0;
    const bool ended = QTest::qWaitFor([&] {
        g = sourceFacts(env, id).value(QStringLiteral("genuine"));
        if (claimOn(env, id)) claimStrikes = qMax(claimStrikes, g.strikes);
        return env.info(id).state == TransferState::Completed || g.banned || (!otherFile && g.strikes > 0);
    }, 120000);
    QTest::qWait(300);
    g = sourceFacts(env, id).value(QStringLiteral("genuine"));
    const TransferInfo t = env.info(id);
    const QHash<QString, SourceFacts> facts = sourceFacts(env, id);
    for (auto it = facts.cbegin(); it != facts.cend(); ++it)
        qInfo("  source %s: strikes %d, banned %d (%s)", qPrintable(it.key()), it->strikes, int(it->banned), qPrintable(it->why));
    qInfo("%s: ended %d, state %d (%s); the servent that named no root: strikes %d, banned %d (%s)", otherFile ? "root of another file" : "made-up root",
          int(ended), int(t.state), qPrintable(t.statusText), g.strikes, int(g.banned), qPrintable(g.why));
    QVERIFY2((otherFile || g.strikes == 0) && claimStrikes == 0 && !g.banned, qPrintable(dump(t)));
    QTRY_VERIFY2_WITH_TIMEOUT(env.info(id).state == TransferState::Completed, qPrintable(dump(env.info(id))), 120000);
    QCOMPARE(readFile(env.info(id).savePath), data);
    g = sourceFacts(env, id).value(QStringLiteral("genuine"));
    QVERIFY2((otherFile || g.strikes == 0) && !g.banned, qPrintable(g.why));
}

// A query hit declares its servent's id and address itself: a forged hit names an honest servent (its id, its address)
// with a tiger root. The honest servent's own hit named the SHA-1 only; its bytes are the file. Nothing is held against
// it for the forged naming in each of the three endings of the end check: no ban, and no strike while the root is a claim
// or at the check:
//  * "made-up root": the file matches its SHA-1, not the root;
//  * "root of another file": another party sends that file's tree and bytes, the file does not match its SHA-1 (the
//    round after that check follows the ordinary rule: a strike for bytes in a failed file again is the bytes', not the
//    naming's);
//  * "true root": the root is the file's, a third party damages blocks (it alone answers, once the file proves the tree)
void TstEngineTthClaim::forgedHitNamesAnHonestServent_data()
{
    QTest::addColumn<int>("ending");
    QTest::newRow("made-up root") << 0;
    QTest::newRow("root of another file") << 1;
    QTest::newRow("true root") << 2;
}

void TstEngineTthClaim::forgedHitNamesAnHonestServent()
{
    QFETCH(int, ending);
    Env env(QStringLiteral("tthclaim-forged-%1").arg(ending), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6221);
    const QByteArray other = randomBytes(40 * kUnit + 100, 6222);
    const QList<QByteArray> tree = ending == 0 ? madeUpLeaves(data.size(), kUnit, 6223) : tthLeaves(ending == 1 ? other : data, kUnit);
    FileHashes said = hashesOf(data, 1);
    said.tth = hash::TigerTree::rootFromLevel(tree);
    SourceConfig honestCfg;
    honestCfg.data = data;
    honestCfg.bytesPerSec = 256 * 1024;
    const SearchSource honest = gn->addSource(QStringLiteral("gnut://198.51.100.91/f"), honestCfg, QStringLiteral("honest"));   // SHA-1 only
    SearchSource forged = honest;   // the honest servent's id and address, with the root: the forger's words
    forged.extra.insert(QStringLiteral("hashes"), said.toVariant());
    QList<SearchSource> sources{forged, honest};
    if (ending == 1) {
        SourceConfig o;
        o.data = other;
        o.bytesPerSec = 1 << 20;
        sources << gn->addSource(QStringLiteral("gnut://192.0.2.92/f"), o, QStringLiteral("forger"));
    } else if (ending == 2) {
        SourceConfig bad = honestCfg;
        bad.bytesPerSec = 1 << 20;
        for (qint64 u = 0; u < 40; u += 2) bad.corrupt << qMakePair(u * kUnit + 100, u * kUnit + 104);
        sources << gn->addSource(QStringLiteral("gnut://192.0.2.92/f"), bad, QStringLiteral("forger"));
    }
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 07.bin"), data, said, sources));
    QVERIFY(!id.isEmpty());
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tree);
    int worstStrikes = 0, bans = 0;
    const bool done = QTest::qWaitFor([&] {
        const SourceFacts h = sourceFacts(env, id).value(QStringLiteral("honest"));
        const QVariantMap dbg = env.engine->debugInfo(id);
        // up to the first whole-file round after the tree went (a round that blames nobody)
        if (ending != 1 || dbg.value(QStringLiteral("tthClaim")).toBool() || dbg.value(QStringLiteral("claimTreeDropped")).toBool())
            worstStrikes = qMax(worstStrikes, h.strikes);
        bans += h.banned ? 1 : 0;
        return env.info(id).state == TransferState::Completed || bans > 0;
    }, 120000);
    QTest::qWait(300);
    const TransferInfo t = env.info(id);
    const QHash<QString, SourceFacts> facts = sourceFacts(env, id);
    for (auto it = facts.cbegin(); it != facts.cend(); ++it)
        qInfo("  source %s: strikes %d, banned %d (%s)", qPrintable(it.key()), it->strikes, int(it->banned), qPrintable(it->why));
    const SourceFacts h = facts.value(QStringLiteral("honest"));
    if (ending != 1) worstStrikes = qMax(worstStrikes, h.strikes);
    qInfo("forged hit, %s: done %d, state %d (%s); the honest servent: most strikes %d, banned %d",
          QTest::currentDataTag(), int(done), int(t.state), qPrintable(t.statusText), worstStrikes, int(h.banned || bans > 0));
    QVERIFY2(worstStrikes == 0 && bans == 0 && !h.banned, qPrintable(dump(t)));
    QVERIFY2(done && t.state == TransferState::Completed, qPrintable(dump(t)));
    QCOMPARE(readFile(t.savePath), data);
}

// The false tree describes a file that shares its first half with the real one: the genuine servent's blocks of that
// half pass it, so its bytes are in the failed file beside the claimant's. The tree chose whose bytes got in: the first
// whole-file failure after it is dropped blames nobody. From then on the ordinary rule: the claimant, whose copy fails
// again, answers for it; the genuine servent is never banned and the file completes
void TstEngineTthClaim::falseTreeOverASharedPrefix()
{
    Env env(QStringLiteral("tthclaim-prefix"), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6231);
    QByteArray other = data;
    other.replace(20 * kUnit, other.size() - 20 * kUnit, randomBytes(other.size() - 20 * kUnit, 6232));
    const QList<QByteArray> lie = tthLeaves(other, kUnit);
    FileHashes said = hashesOf(data, 1);
    said.tth = hash::TigerTree::rootFromLevel(lie);
    SourceConfig claimant;
    claimant.data = other;
    claimant.bytesPerSec = 1 << 20;
    SourceConfig genuine;
    genuine.data = data;
    genuine.bytesPerSec = 384 * 1024;
    SearchSource first = gn->addSource(QStringLiteral("gnut://192.0.2.95/f"), claimant, QStringLiteral("claimant"));
    first.extra.insert(QStringLiteral("hashes"), said.toVariant());
    const SearchSource second = gn->addSource(QStringLiteral("gnut://198.51.100.96/f"), genuine, QStringLiteral("genuine"));   // SHA-1 only
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 08.bin"), data, said, {first, second}));
    QVERIFY(!id.isEmpty());
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, lie);
    bool genuineBanned = false;
    const bool done = QTest::qWaitFor([&] {
        genuineBanned = genuineBanned || sourceFacts(env, id).value(QStringLiteral("genuine")).banned;
        const TransferState st = env.info(id).state;
        return st == TransferState::Completed || st == TransferState::Error || st == TransferState::Paused || genuineBanned;
    }, 180000);
    const TransferInfo t = env.info(id);
    const QHash<QString, SourceFacts> facts = sourceFacts(env, id);
    for (auto it = facts.cbegin(); it != facts.cend(); ++it)
        qInfo("  source %s: strikes %d, banned %d (%s)", qPrintable(it.key()), it->strikes, int(it->banned), qPrintable(it->why));
    const SourceFacts c = facts.value(QStringLiteral("claimant"));
    qInfo("false tree over a shared prefix: done %d, state %d (%s), whole-file failures %d; the genuine servent banned %d; the claimant strikes %d banned %d",
          int(done), int(t.state), qPrintable(t.statusText), env.engine->debugInfo(id).value(QStringLiteral("wholeFileFailures")).toInt(),
          int(genuineBanned), c.strikes, int(c.banned));
    QVERIFY2(!genuineBanned, qPrintable(dump(t)));
    QVERIFY2(done && t.state == TransferState::Completed, qPrintable(dump(t)));
    QCOMPARE(readFile(t.savePath), data);
    QVERIFY2(c.strikes > 0 || c.banned, "the claimant's copy failed the whole file again and it was not held to account");
}

// A claimed root of ANOTHER file: the claimant's blocks pass its tree, the whole file fails the SHA-1, the root is
// dropped and rejected. The user then clicks a result row again (it joins the download), and the claimant sends a tree
// again. A root the finished file disproved never comes back, by any road and also not as a trusted root (its tree
// would strike the genuine servent and its blocks would be offered as the file's); a NEW root on that row is a claim
// again (a joined request made from hits is not the user's own knowledge), with no second free round:
//  * "same root": the row names the disproved root again;
//  * "new root": the row names another root (a made-up tree);
//  * "same root after a restart": the program restarts between the drop and the second click
void TstEngineTthClaim::rootTheFileDisprovedNotTrustedWhenTheRowComesAgain_data()
{
    QTest::addColumn<bool>("newRoot");
    QTest::addColumn<bool>("restart");
    QTest::newRow("same root") << false << false;
    QTest::newRow("new root") << true << false;
    QTest::newRow("same root after a restart") << false << true;
}

void TstEngineTthClaim::rootTheFileDisprovedNotTrustedWhenTheRowComesAgain()
{
    QFETCH(bool, newRoot);
    QFETCH(bool, restart);
    Env env(QStringLiteral("tthclaim-again-%1%2").arg(int(newRoot)).arg(int(restart)), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6215);
    const QByteArray other = randomBytes(40 * kUnit + 100, 6216);
    FileHashes said = hashesOf(data, 1);
    said.tth = tthRoot(other);
    SourceConfig liar;
    liar.data = other;
    liar.bytesPerSec = 2 << 20;
    SourceConfig genuine;
    genuine.data = data;
    genuine.bytesPerSec = 128 * 1024;
    SearchSource first = gn->addSource(QStringLiteral("gnut://192.0.2.86/f"), liar, QStringLiteral("claimant"));
    first.extra.insert(QStringLiteral("hashes"), said.toVariant());
    gn->onFind = {gn->addSource(QStringLiteral("gnut://198.51.100.87/f"), genuine, QStringLiteral("genuine"))};   // a SHA-1 only hit
    gn->findDelayMs = 6000;
    env.engineUp();
    const DownloadRequest r = req(QStringLiteral("Sample Show 07.bin"), data, said, {first});
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tthLeaves(other, kUnit));
    // the claimant's file is put together and fails the SHA-1: the root goes
    QTRY_VERIFY2_WITH_TIMEOUT(env.info(id).hashes.tth.isEmpty(), qPrintable(dump(env.info(id))), 30000);
    qInfo("after the first round: tth %s, state %d (%s)", env.info(id).hashes.tth.toHex().constData(), int(env.info(id).state),
          qPrintable(env.info(id).statusText));
    if (restart) {
        env.engineDown(true);
        env.engineUp();
    }
    // the row again (with the same root, or a new one)
    DownloadRequest r2 = r;
    QList<QByteArray> tree2 = tthLeaves(other, kUnit);
    if (newRoot) {
        tree2 = madeUpLeaves(data.size(), kUnit, 6217);
        r2.hashes.tth = hash::TigerTree::rootFromLevel(tree2);
        SearchSource f2 = first;
        f2.extra.insert(QStringLiteral("hashes"), r2.hashes.toVariant());
        r2.sources = {f2};
    }
    const QString again = env.engine->download(r2);
    qInfo("the row clicked again: %s", again == id ? "joined the download" : qPrintable(again));
    QTest::qWait(300);
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tree2);
    FileHashes bySha1;
    bySha1.sha1 = said.sha1;
    int claimStrikes = 0;
    bool banned = false, trustedAgain = false;
    qint64 offered = 0;
    const bool settled = QTest::qWaitFor([&] {
        const SourceFacts g = sourceFacts(env, id).value(QStringLiteral("genuine"));
        const TransferInfo ti = env.info(id);
        if (!ti.hashes.tth.isEmpty()) {
            if (claimOn(env, id)) claimStrikes = qMax(claimStrikes, g.strikes);
            else if (ti.state != TransferState::Completed) trustedAgain = true;
        }
        banned |= g.banned;
        QList<QPair<qint64, qint64>> have;
        if (env.library->partialRanges(bySha1, &have)) for (const auto &x : have) offered = qMax(offered, x.second - x.first);
        return ti.state == TransferState::Completed || claimStrikes > 0 || banned || offered > 0 || trustedAgain;
    }, 90000);
    const TransferInfo t = env.info(id);
    const QHash<QString, SourceFacts> facts = sourceFacts(env, id);
    for (auto it = facts.cbegin(); it != facts.cend(); ++it)
        qInfo("  source %s: strikes %d, banned %d (%s)", qPrintable(it.key()), it->strikes, int(it->banned), qPrintable(it->why));
    qInfo("settled %d", int(settled));
    qInfo("after the row came again (%s): tth %s (the disproved root: %s), trusted while running %d, genuine strikes under a claim %d banned %d, largest range offered under the SHA-1 %lld, state %d (%s)",
          QTest::currentDataTag(), t.hashes.tth.toHex().constData(), t.hashes.tth == said.tth ? "yes" : "no", int(trustedAgain), claimStrikes,
          int(banned), static_cast<long long>(offered), int(t.state), qPrintable(t.statusText));
    QVERIFY2(t.hashes.tth != said.tth && !trustedAgain && claimStrikes == 0 && !banned && offered == 0, qPrintable(dump(t)));
    QTRY_VERIFY2_WITH_TIMEOUT(env.info(id).state == TransferState::Completed, qPrintable(dump(env.info(id))), 90000);
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(env.info(id).hashes.tth != said.tth);
}

// A result row for a file known by its SHA-1 has a BitTorrent source (an index's or an OctoMX user's) whose magnet names
// the SHA-1 with a tiger root of ANOTHER file (a bitprint). That root is the index's or the user's word, not the user's
// own knowledge: it must not judge the genuine Gnutella servent found later, and nothing it "verified" may be offered.
// What holds it: a BitTorrent source's magnet is a hint (addSources); the claim rule of learnHashes is not reached here
// (rootLearnedByATorrentsDownloadIsAClaim and rootOfAConfirmedCandidateIsAClaim prove that rule)
void TstEngineTthClaim::rootInATorrentSourcesMagnetIsNotTrusted()
{
    Env env(QStringLiteral("tthclaim-btmagnet"), true);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6217);
    const QByteArray other = randomBytes(40 * kUnit + 100, 6218);
    FileHashes chosen = hashesOf(data, 1);
    FileHashes said = chosen;
    said.tth = tthRoot(other);
    said.btih = QByteArray(20, '\x5a');
    SearchSource bt;
    bt.net = Net::BitTorrent;
    bt.uri = said.toMagnet(QStringLiteral("Sample Show 08.bin"), data.size());
    SourceConfig genuine;
    genuine.data = data;
    genuine.bytesPerSec = 256 * 1024;
    gn->onFind = {gn->addSource(QStringLiteral("gnut://198.51.100.88/f"), genuine, QStringLiteral("genuine"))};   // a SHA-1 only hit
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 08.bin"), data, chosen, {bt}));
    QVERIFY(!id.isEmpty());
    QTest::qWait(500);
    const TransferInfo early = env.info(id);
    qInfo("after the request: tth %s (the magnet's: %s), btih %s, claim %d", early.hashes.tth.toHex().constData(),
          early.hashes.tth == said.tth ? "yes" : "no", early.hashes.btih.toHex().constData(), int(claimOn(env, id)));
    // the magnet's root is no trusted root: a hint, or a claim
    QVERIFY(early.hashes.tth != said.tth || claimOn(env, id));
    // a torrent only the source's giver named is a hint, not the download's identity
    QVERIFY(early.hashes.btih.isEmpty());
    gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tthLeaves(other, kUnit));
    FileHashes bySha1;
    bySha1.sha1 = chosen.sha1;
    int strikes = 0;
    bool banned = false;
    qint64 offered = 0;
    const bool ended = QTest::qWaitFor([&] {
        const SourceFacts g = sourceFacts(env, id).value(QStringLiteral("genuine"));
        strikes = qMax(strikes, g.strikes);
        banned |= g.banned;
        QList<QPair<qint64, qint64>> have;
        if (env.library->partialRanges(bySha1, &have)) for (const auto &x : have) offered = qMax(offered, x.second - x.first);
        return env.info(id).state == TransferState::Completed || strikes > 0 || banned;
    }, 60000);
    const TransferInfo t = env.info(id);
    qInfo("root from a torrent source's magnet: ended %d, tth now %s, genuine strikes %d banned %d, offered %lld, state %d (%s)",
          int(ended), t.hashes.tth.toHex().constData(), strikes, int(banned), static_cast<long long>(offered), int(t.state),
          qPrintable(t.statusText));
    QVERIFY2(strikes == 0 && !banned, qPrintable(dump(t)));
    QTRY_VERIFY2_WITH_TIMEOUT(env.info(id).state == TransferState::Completed, qPrintable(dump(env.info(id))), 60000);
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(env.info(id).hashes.tth != said.tth);
}

// A name-and-size candidate of another network declares the file's SHA-1 and a tiger root of ANOTHER file. Its part
// verifies under the download's own judge (eD2k): its declared kinds join the download, but the root among them is still
// the candidate's word, a claim: it is linked to nothing (a false root would be spread under the file's true hashes),
// the finished file matches its other hashes and drops that root, nobody is struck, the file is not failed for it
void TstEngineTthClaim::rootOfAConfirmedCandidateIsAClaim()
{
    Env env(QStringLiteral("tthclaim-confirmed"));
    LogSeen log;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    const QByteArray data = randomBytes(6 * 1000 * 1000, 6219);   // one eD2k part
    const QByteArray other = randomBytes(data.size(), 6220);
    const FileHashes ed2k = hashesOf(data, 2);
    FileHashes claim = hashesOf(data, 1);
    claim.tth = tthRoot(other);
    SourceConfig slow, cand;
    slow.data = cand.data = data;
    slow.bytesPerSec = 200 * 1024;
    cand.bytesPerSec = 4 << 20;
    const SearchSource st = ed->addSource(QStringLiteral("ed2k://198.51.100.20/f"), slow, QStringLiteral("edpeer"));
    SearchSource sc = gn->addSource(QStringLiteral("gnut://198.51.100.21/f"), cand, QStringLiteral("candpeer"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), claim.toVariant());
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 09.bin"), data, ed2k, {st, sc}));
    QVERIFY(!id.isEmpty());
    int strikes = 0;
    bool banned = false;
    const bool ended = QTest::qWaitFor([&] {
        for (const SourceFacts &f : sourceFacts(env, id)) {
            strikes = qMax(strikes, f.strikes);
            banned |= f.banned;
        }
        const TransferState st = env.info(id).state;
        return st == TransferState::Completed || st == TransferState::Error || st == TransferState::Paused || strikes > 0 || banned;
    }, 90000);
    const TransferInfo t = env.info(id);
    qInfo("root of a confirmed candidate: ended %d, sha1 joined %d, tth now %s (the candidate's: %s), strikes %d banned %d, "
          "candidate served %lld, state %d (%s)", int(ended), int(t.hashes.sha1 == claim.sha1), t.hashes.tth.toHex().constData(),
          t.hashes.tth == claim.tth ? "yes" : "no", strikes, int(banned), static_cast<long long>(gn->source(QStringLiteral("gnut://198.51.100.21/f"))->served),
          int(t.state), qPrintable(t.statusText));
    QVERIFY(gn->source(QStringLiteral("gnut://198.51.100.21/f"))->served > 0);   // the candidate's part was used
    // the end check's verdict: the candidate's root is not the file's (dropped), not "the tree is the file's"
    QVERIFY(LogSeen::any("the whole file does not have the claimed tiger tree root: the root is dropped, nobody blamed"));
    QVERIFY(!LogSeen::any("the claimed tiger tree root: the tree is the file's"));
    QVERIFY2(strikes == 0 && !banned, qPrintable(dump(t)));
    QVERIFY2(t.state == TransferState::Completed, qPrintable(dump(t)));
    QCOMPARE(readFile(t.savePath), data);
    QCOMPARE(t.hashes.sha1, claim.sha1);   // the candidate was confirmed: its SHA-1 joined
    QVERIFY(t.hashes.tth != claim.tth);
    int linked = 0, withRoot = 0;
    for (const FileHashes &h : ov->publishedLinks) {
        linked += h.sha1 == claim.sha1 && h.ed2k == ed2k.ed2k;
        withRoot += h.tth == claim.tth;
    }
    qInfo("links published: %d with the file's SHA-1 and eD2k hash, %d with the candidate's root", linked, withRoot);
    QVERIFY(linked > 0);
    QCOMPARE(withRoot, 0);
    HashLinksDao links(env.db.get());
    QVERIFY(links.expand(ed2k).tth != claim.tth);
}

// The same confirmed candidate, a file of three eD2k parts: while the download runs, the parts the eD2k part hashes verified
// are offered to other users, under the hashes the user chose (eD2k) only. The candidate's root is still a claim and its
// SHA-1 is its word as well (true or not): the parts are offered under neither before the whole file proved them (a
// false hash would be spread under the file's true parts, the same as by a link)
void TstEngineTthClaim::claimedRootNotOfferedWithTheVerifiedParts_data()
{
    QTest::addColumn<bool>("trueSha1");
    QTest::newRow("its SHA-1 the file's") << true;
    QTest::newRow("its SHA-1 another file's") << false;
}

void TstEngineTthClaim::claimedRootNotOfferedWithTheVerifiedParts()
{
    QFETCH(bool, trueSha1);
    Env env(QStringLiteral("tthclaim-confirmed-serve"), true);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * 9728000 + 600 * 1000, 6221);   // three eD2k parts: offered while it runs
    const QByteArray other = randomBytes(data.size(), 6222);
    const FileHashes ed2k = hashesOf(data, 2);
    FileHashes claim = hashesOf(trueSha1 ? data : other, 1);
    claim.tth = tthRoot(other);
    SourceConfig slow, cand;
    slow.data = cand.data = data;
    slow.bytesPerSec = 24 * 1024;
    cand.bytesPerSec = 512 * 1024;
    const SearchSource st = ed->addSource(QStringLiteral("ed2k://198.51.100.30/f"), slow, QStringLiteral("edpeer"));
    SearchSource sc = gn->addSource(QStringLiteral("gnut://198.51.100.31/f"), cand, QStringLiteral("candpeer"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), claim.toVariant());
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 10.bin"), data, ed2k, {st, sc}));
    QVERIFY(!id.isEmpty());
    ed->emitHashSet(id, QStringLiteral("ed2k-parts"), 9728000, ed2kParts(data));
    FileHashes byRoot;
    byRoot.tth = claim.tth;
    FileHashes bySha1;
    bySha1.sha1 = claim.sha1;
    FileHashes byEd2k;
    byEd2k.ed2k = ed2k.ed2k;
    const auto largest = [&env](const FileHashes &h) {
        qint64 most = 0;
        QList<QPair<qint64, qint64>> have;
        if (env.library->partialRanges(h, &have)) for (const auto &x : have) most = qMax(most, x.second - x.first);
        return most;
    };
    bool claimSeen = false, sha1Joined = false, treeSent = false, otherJudge = false;
    qint64 underRoot = 0, underSha1 = 0, underEd2k = 0;
    QElapsedTimer sinceOffered;
    (void)QTest::qWaitFor([&] {
        claimSeen |= claimOn(env, id);
        sha1Joined |= env.info(id).hashes.sha1 == claim.sha1;
        if (sha1Joined && !treeSent) {   // the candidate's tree: a learned tiger tree never judges over the user's eD2k parts
            gn->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tthLeaves(other, kUnit));
            treeSent = true;
        }
        if (treeSent && env.info(id).state != TransferState::Completed)
            otherJudge |= env.engine->debugInfo(id).value(QStringLiteral("judge")).toString() != QLatin1String("eD2k part hashes");
        underRoot = qMax(underRoot, largest(byRoot));
        underSha1 = qMax(underSha1, largest(bySha1));
        underEd2k = qMax(underEd2k, largest(byEd2k));
        if (underEd2k > 0 && !sinceOffered.isValid()) sinceOffered.start();
        const TransferState s = env.info(id).state;
        return (sinceOffered.isValid() && sinceOffered.elapsed() > 3000) || s == TransferState::Completed || s == TransferState::Error;
    }, 90000);
    const TransferInfo t = env.info(id);
    qInfo("claimed root and verified parts: claim seen %d, SHA-1 joined %d, largest range offered under the eD2k hash %lld, "
          "under the candidate's root %lld, under the candidate's SHA-1 %lld, state %d (%s)", int(claimSeen), int(sha1Joined),
          static_cast<long long>(underEd2k), static_cast<long long>(underRoot), static_cast<long long>(underSha1), int(t.state),
          qPrintable(t.statusText));
    QVERIFY(claimSeen);
    QVERIFY(sha1Joined);   // the candidate was confirmed while the download ran
    QVERIFY(!otherJudge);  // the user's eD2k parts judged throughout
    QVERIFY(underEd2k > 0);   // partial sharing under the user's own hash, as before (a verified part)
    QCOMPARE(underRoot, qint64(0));
    QCOMPARE(underSha1, qint64(0));
    QTRY_VERIFY2_WITH_TIMEOUT(env.info(id).state == TransferState::Completed, qPrintable(dump(env.info(id))), 90000);
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// A download of a torrent only (its info-hash, no file hash) learns a tiger root on the way (a result row joined), of
// ANOTHER file. No other whole-file kind can check it, the pieces judge every byte: the root is still someone's word, a
// claim. It goes into no link and the partial file is not offered under it; the finished file drops it, nobody blamed
void TstEngineTthClaim::rootLearnedByATorrentsDownloadIsAClaim()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("tthclaim-torrent"), true);
    LogSeen log;
    env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6223);
    const QByteArray other = randomBytes(data.size(), 6224);
    const QString tid = be.makeTorrent(QStringLiteral("Sample Show 11.bin"), {{QStringLiteral("Sample Show 11.bin"), data}}, 64 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 2;
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("Sample Show 11.bin");
    r.size = data.size();
    r.hashes.btih = QByteArray::fromHex(tid.toLatin1());
    r.uri = QStringLiteral("magnet:?xt=urn:btih:%1&dn=Sample%20Show%2011.bin").arg(tid);
    SearchSource bt;
    bt.net = Net::BitTorrent;
    bt.uri = r.uri;
    r.sources << bt;
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString(), QStringLiteral("torrent"), 20000);
    FileHashes said;
    said.tth = tthRoot(other);
    DownloadRequest join;   // a result row joined (the eD2k network's answers vouch for nothing but an AICH root)
    join.name = r.name;
    join.size = r.size;
    join.hashes = r.hashes;
    join.hashes.tth = said.tth;
    QCOMPARE(env.engine->download(join), id);
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).hashes.tth == said.tth || env.info(id).state == TransferState::Completed, 10000);
    const bool claimed = claimOn(env, id);
    FileHashes byRoot;
    byRoot.tth = said.tth;
    qint64 underRoot = 0;
    (void)QTest::qWaitFor([&] {
        QList<QPair<qint64, qint64>> have;
        if (env.library->partialRanges(byRoot, &have)) for (const auto &x : have) underRoot = qMax(underRoot, x.second - x.first);
        return env.info(id).state == TransferState::Completed;
    }, 60000);
    QTRY_VERIFY2_WITH_TIMEOUT(env.info(id).state == TransferState::Completed, qPrintable(dump(env.info(id))), 60000);
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).hashes.tth != said.tth, 30000);   // the finished file decided it
    int withRoot = 0;
    for (const FileHashes &h : ov->publishedLinks) withRoot += h.tth == said.tth;
    qInfo("root learned by a torrent's download: claim %d, offered under it %lld, links with it %d, tth now %s", int(claimed),
          static_cast<long long>(underRoot), withRoot, env.info(id).hashes.tth.toHex().constData());
    QVERIFY(claimed);
    QCOMPARE(underRoot, qint64(0));
    QCOMPARE(withRoot, 0);
    QVERIFY(LogSeen::any("does not have the claimed tiger tree root: the root is dropped, nobody blamed"));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [btfix11-618] a running download of a one-file torrent meets a second request for the torrent (another result row: the
// same info-hash, a tiger root and a source more): no second row, the root taken (as a claim), the source added; the same
// torrent asked for by its magnet alone adds nothing and makes no row either
void TstEngineTthClaim::requestJoinsARunningTorrentsRow()
{
    FakeTorrentBackend be;   // outlives the engine
    Env env(QStringLiteral("tthclaim-joins"), true);
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6323);
    const QString name = QStringLiteral("Sample Show 12.bin");
    const QString tid = be.makeTorrent(name, {{name, data}}, 64 * 1024);
    be.known[tid].peerPiecesPerTick = 1;
    be.known[tid].peers = 2;
    SourceConfig c;
    c.data = data;
    const SearchSource web = http->addSource(QStringLiteral("http://a/") + name, c);
    env.engineUp(&be);
    DownloadRequest r;
    r.name = name;
    r.size = data.size();
    r.hashes.btih = QByteArray::fromHex(tid.toLatin1());
    r.uri = QStringLiteral("magnet:?xt=urn:btih:%1&dn=Sample%20Show%2012.bin").arg(tid);
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("store")).toString(), QStringLiteral("torrent"), 20000);
    QVERIFY(env.info(id).state != TransferState::Completed);
    const auto hasWeb = [&] {
        for (const TransferSource &s : env.info(id).sources)
            if (s.net == Net::Http) return true;
        return false;
    };
    QVERIFY(!hasWeb());
    DownloadRequest join;
    join.name = name;
    join.size = r.size;
    join.hashes = r.hashes;
    join.hashes.tth = tthRoot(data);
    join.sources << web;
    QCOMPARE(env.engine->download(join), id);
    QTRY_VERIFY_WITH_TIMEOUT(hasWeb(), 10000);
    QCOMPARE(env.info(id).hashes.tth, join.hashes.tth);
    QCOMPARE(env.engine->download(r), id);
    QCOMPARE(env.engine->downloads().size(), 1);
    // paused by the user: the request is taken, the row stays paused and says so
    env.engine->pause(id);
    QTRY_COMPARE_WITH_TIMEOUT(env.info(id).state, TransferState::Paused, 10000);
    {
        QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
        QCOMPARE(env.engine->download(join), id);
        QCOMPARE(notices.count(), 1);
        QVERIFY2(notices.at(0).at(1).toString().contains(QLatin1String("paused")), qPrintable(notices.at(0).at(1).toString()));
        QCOMPARE(env.info(id).state, TransferState::Paused);
    }
    env.engine->resume(id);
    QTRY_VERIFY2_WITH_TIMEOUT(env.info(id).state == TransferState::Completed, qPrintable(dump(env.info(id))), 60000);
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// The confirmed candidate of claimedRootNotOfferedWithTheVerifiedParts names a SHA-1 of another file. Before a restart it
// is offered nowhere (hashesForOthers). The user restarts the download (Restart Download): the new record takes only the
// user's own request (eD2k), the candidate's SHA-1 stays learned on the way: offered under nothing, linked with nothing.
// The parts are offered under the eD2k hash again as before
void TstEngineTthClaim::restartMakesNoLearnedHashTheUsersOwn()
{
    Env env(QStringLiteral("tthclaim-restart"), true);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    const QByteArray data = randomBytes(2 * 9728000 + 600 * 1000, 6241);
    const QByteArray other = randomBytes(data.size(), 6242);
    const FileHashes ed2k = hashesOf(data, 2);
    FileHashes claim = hashesOf(other, 1);
    claim.tth = tthRoot(other);
    SourceConfig slow, cand;
    slow.data = cand.data = data;
    slow.bytesPerSec = 24 * 1024;
    cand.bytesPerSec = 256 * 1024;
    const SearchSource st = ed->addSource(QStringLiteral("ed2k://198.51.100.50/f"), slow, QStringLiteral("edpeer"));
    SearchSource sc = gn->addSource(QStringLiteral("gnut://198.51.100.51/f"), cand, QStringLiteral("candpeer"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), claim.toVariant());
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 13.bin"), data, ed2k, {st, sc}));
    QVERIFY(!id.isEmpty());
    ed->emitHashSet(id, QStringLiteral("ed2k-parts"), 9728000, ed2kParts(data));
    FileHashes bySha1;
    bySha1.sha1 = claim.sha1;
    FileHashes byEd2k;
    byEd2k.ed2k = ed2k.ed2k;
    const auto largest = [&env](const FileHashes &h) {
        qint64 most = 0;
        QList<QPair<qint64, qint64>> have;
        if (env.library->partialRanges(h, &have)) for (const auto &x : have) most = qMax(most, x.second - x.first);
        return most;
    };
    const auto linked = [ov, &claim] {
        int n = 0;
        for (const FileHashes &h : ov->publishedLinks) n += h.sha1 == claim.sha1;
        return n;
    };
    qint64 beforeRestart = 0;
    QVERIFY(QTest::qWaitFor([&] {
        beforeRestart = qMax(beforeRestart, largest(bySha1));
        return env.info(id).hashes.sha1 == claim.sha1;   // the candidate was confirmed: its SHA-1 learned
    }, 60000));
    const int linksBefore = linked();
    QString why;
    const bool can = env.engine->canRestartDownload(id, &why);
    QVERIFY2(can, qPrintable(why));
    QVERIFY(env.engine->restartDownload(id));
    qint64 afterRestart = 0, ed2kAfter = 0;
    QElapsedTimer sinceOffered;
    (void)QTest::qWaitFor([&] {
        afterRestart = qMax(afterRestart, largest(bySha1));
        ed2kAfter = qMax(ed2kAfter, largest(byEd2k));
        if (ed2kAfter > 0 && !sinceOffered.isValid()) sinceOffered.start();
        const TransferState s = env.info(id).state;
        return (sinceOffered.isValid() && sinceOffered.elapsed() > 3000) || s == TransferState::Completed || s == TransferState::Error;
    }, 120000);
    qInfo("restart: largest range offered under the candidate's SHA-1 before the restart %lld, after it %lld, under the eD2k "
          "hash after it %lld; links with it before %d, after %d; SHA-1 after the restart %s; state %d (%s)",
          static_cast<long long>(beforeRestart), static_cast<long long>(afterRestart), static_cast<long long>(ed2kAfter), linksBefore,
          linked(), env.info(id).hashes.sha1 == claim.sha1 ? "the candidate's" : "not the candidate's", int(env.info(id).state),
          qPrintable(dump(env.info(id))));
    QCOMPARE(beforeRestart, qint64(0));
    QCOMPARE(linksBefore, 0);
    QCOMPARE(afterRestart, qint64(0));
    QCOMPARE(linked(), 0);
    QVERIFY(ed2kAfter > 0);   // the user's own hash: offered as before
}

// A row's tiger root that came with Gnutella hits is a claim. The user restarts the download: the root stays a claim (it
// is not decided again from scratch, nor taken as trusted), the restart starts from the user's request
void TstEngineTthClaim::restartKeepsAClaimAClaim()
{
    Env env(QStringLiteral("tthclaim-restart-claim"));
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(40 * kUnit + 100, 6243);
    const QByteArray other = randomBytes(data.size(), 6244);
    FileHashes said = hashesOf(data, 1);
    said.tth = tthRoot(other);
    SourceConfig slow;
    slow.data = data;
    slow.bytesPerSec = 16 * 1024;
    const SearchSource s = gn->addSource(QStringLiteral("gnut://198.51.100.60/f"), slow, QStringLiteral("servent"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 14.bin"), data, said, {s}));
    QVERIFY(!id.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(claimOn(env, id), 10000);
    QString why;
    const bool can = env.engine->canRestartDownload(id, &why);
    QVERIFY2(can, qPrintable(why));
    QVERIFY(env.engine->restartDownload(id));
    QTest::qWait(1500);
    const TransferInfo t = env.info(id);
    qInfo("claim after the restart: %d, tth %s (the claimed: %s)", int(claimOn(env, id)), t.hashes.tth.toHex().constData(),
          t.hashes.tth == said.tth ? "yes" : "no");
    QCOMPARE(t.hashes.sha1, said.sha1);
    QVERIFY(t.hashes.tth != said.tth || claimOn(env, id));
}

// The user chose a file by its SHA-1 and tiger root (no Gnutella hit: the root is the user's own). An eD2k copy found by
// name and size (a candidate) names the eD2k hash of ANOTHER file: the same bytes but its last part. A block of the part
// both files share verifies against the tiger tree: the candidate is confirmed, its eD2k hash learned. Its part hashes
// come and a source of it: they never judge in the place of the user's own tiger tree. The other file's last part is
// refused by the tree, its sender is the one struck, nothing of the other file is offered under the chosen hashes
void TstEngineTthClaim::confirmedCandidatesHashJudgesWhatIsOfferedUnderTheChosenHashes()
{
    Env env(QStringLiteral("tthclaim-ownset"), true);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const qint64 P = 9728000;
    const QByteArray data = randomBytes(2 * P + 600 * 1000, 6231);
    QByteArray fake = data;
    const QByteArray tail = randomBytes(data.size() - 2 * P, 6232);
    fake.replace(2 * P, tail.size(), tail);   // another file: its last eD2k part differs
    FileHashes chosen = hashesOf(data, 1);
    chosen.tth = tthRoot(data);
    const FileHashes claim = hashesOf(fake, 2);   // the candidate's eD2k hash (of the other file)
    SourceConfig honest, cand, more;
    honest.data = data;
    honest.bytesPerSec = 512 * 1024;
    cand.data = fake;                          // the part it has is the same in both files
    cand.bytesPerSec = 2 * 1024 * 1024;
    cand.avail << qMakePair(P, 2 * P);
    more.data = fake;                          // the eD2k network's source of the other file, found by its hash
    more.bytesPerSec = 2 * 1024 * 1024;
    more.avail << qMakePair(2 * P, qint64(fake.size()));
    const SearchSource sh = ov->addSource(QStringLiteral("ovl://198.51.100.40/f"), honest, QStringLiteral("honestpeer"));
    SearchSource sc = ed->addSource(QStringLiteral("ed2k://198.51.100.41/f"), cand, QStringLiteral("candpeer"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), claim.toVariant());
    const SearchSource sm = ed->addSource(QStringLiteral("ed2k://198.51.100.42/f"), more, QStringLiteral("otherpeer"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 12.bin"), data, chosen, {sh, sc}));
    QVERIFY(!id.isEmpty());
    ov->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tthLeaves(data, kUnit));
    const bool learned = QTest::qWaitFor([&] { return env.info(id).hashes.ed2k == claim.ed2k; }, 60000);
    qInfo("candidate's eD2k hash learned: %d", int(learned));
    QVERIFY(learned);
    ed->emitHashSet(id, QStringLiteral("ed2k-parts"), P, ed2kParts(fake));   // the eD2k network: the part hashes of that hash
    ed->emitSources(id, {sm});                                               // and a source of it
    FileHashes bySha1;
    bySha1.sha1 = chosen.sha1;
    qint64 wrongOffered = 0, offered = 0;
    bool otherJudge = false;
    (void)QTest::qWaitFor([&] {
        if (env.info(id).state != TransferState::Completed)
            otherJudge |= env.engine->debugInfo(id).value(QStringLiteral("judge")).toString() != QLatin1String("the TTH tree");
        QList<QPair<qint64, qint64>> have;
        if (env.library->partialRanges(bySha1, &have)) {
            for (const auto &x : have) {
                offered = qMax(offered, x.second - x.first);
                for (qint64 o = x.first; o < x.second; o += 64 * 1024) {
                    const qint64 n = qMin<qint64>(64 * 1024, x.second - o);
                    const QByteArray got = env.library->read(bySha1, o, n);
                    if (!got.isEmpty() && got != data.mid(o, got.size())) wrongOffered += got.size();
                }
            }
        }
        const TransferState s = env.info(id).state;
        return s == TransferState::Completed || s == TransferState::Error;
    }, 120000);
    const TransferInfo t = env.info(id);
    const QHash<QString, SourceFacts> f = sourceFacts(env, id);
    qInfo("candidate's hash and the judge: largest range offered under the chosen SHA-1 %lld, bytes of the other file offered "
          "under it %lld, another judge seen %d, strikes: other %d (banned %d), honest %d, candidate %d, state %d (%s)",
          static_cast<long long>(offered), static_cast<long long>(wrongOffered), int(otherJudge), f.value(QStringLiteral("otherpeer")).strikes,
          int(f.value(QStringLiteral("otherpeer")).banned), f.value(QStringLiteral("honestpeer")).strikes,
          f.value(QStringLiteral("candpeer")).strikes, int(t.state), qPrintable(dump(t)));
    QCOMPARE(wrongOffered, qint64(0));
    QVERIFY(!otherJudge);   // the user's tiger tree judged throughout
    QVERIFY(f.value(QStringLiteral("otherpeer")).strikes > 0 || f.value(QStringLiteral("otherpeer")).banned);
    QCOMPARE(f.value(QStringLiteral("honestpeer")).strikes, 0);
    QVERIFY(!f.value(QStringLiteral("honestpeer")).banned);
    QCOMPARE(f.value(QStringLiteral("candpeer")).strikes, 0);
    QCOMPARE(t.state, TransferState::Completed);
    QCOMPARE(readFile(t.savePath), data);
}

// [r8] The copy of confirmedCandidatesHashJudgesWhatIsOfferedUnderTheChosenHashes, with a link a download left that pairs
// the chosen SHA-1 with the copy's eD2k hash (origin "download"): it makes that hash nobody's own, the parts it judges are
// not offered (ownKind takes only the library's links)
void TstEngineTthClaim::downloadLinkDoesNotMakeALearnedHashOwn()
{
    Env env(QStringLiteral("tthclaim-r8-dllink"), true);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const qint64 P = 9728000;
    const QByteArray data = randomBytes(2 * P + 600 * 1000, 6231);
    QByteArray fake = data;
    const QByteArray tail = randomBytes(data.size() - 2 * P, 6232);
    fake.replace(2 * P, tail.size(), tail);   // another file: its last eD2k part differs
    FileHashes chosen = hashesOf(data, 1);
    chosen.tth = tthRoot(data);
    const FileHashes claim = hashesOf(fake, 2);   // the candidate's eD2k hash (of the other file)
    SourceConfig honest, cand, more;
    honest.data = data;
    honest.bytesPerSec = 512 * 1024;
    cand.data = fake;                          // the part it has is the same in both files
    cand.bytesPerSec = 2 * 1024 * 1024;
    cand.avail << qMakePair(P, 2 * P);
    more.data = fake;                          // the eD2k network's source of the other file, found by its hash
    more.bytesPerSec = 2 * 1024 * 1024;
    more.avail << qMakePair(2 * P, qint64(fake.size()));
    const SearchSource sh = ov->addSource(QStringLiteral("ovl://198.51.100.40/f"), honest, QStringLiteral("honestpeer"));
    SearchSource sc = ed->addSource(QStringLiteral("ed2k://198.51.100.41/f"), cand, QStringLiteral("candpeer"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), claim.toVariant());
    const SearchSource sm = ed->addSource(QStringLiteral("ed2k://198.51.100.42/f"), more, QStringLiteral("otherpeer"));
    env.engineUp();
    {   // a link a download left (origin "download", as 6.17 wrote what it had been told): the chosen SHA-1 with the copy's
        // eD2k hash. Only a link of this program's library pairs a hash with one of the user's own (ownKind)
        FileHashes l = hashesOf(data, 1);
        l.ed2k = claim.ed2k;
        HashLinksDao(env.db.get()).upsert(l, data.size(), QStringLiteral("Sample Show 12.bin"), QStringLiteral("download"));
    }
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 12.bin"), data, chosen, {sh, sc}));
    QVERIFY(!id.isEmpty());
    ov->emitHashSet(id, QStringLiteral("tth-leaves"), kUnit, tthLeaves(data, kUnit));
    const bool learned = QTest::qWaitFor([&] { return env.info(id).hashes.ed2k == claim.ed2k; }, 60000);
    qInfo("candidate's eD2k hash learned: %d", int(learned));
    QVERIFY(learned);
    ed->emitHashSet(id, QStringLiteral("ed2k-parts"), P, ed2kParts(fake));   // the eD2k network: the part hashes of that hash
    ed->emitSources(id, {sm});                                               // and a source of it
    FileHashes bySha1;
    bySha1.sha1 = chosen.sha1;
    qint64 wrongOffered = 0, offered = 0;
    bool otherJudge = false;
    (void)QTest::qWaitFor([&] {
        if (env.info(id).state != TransferState::Completed)
            otherJudge |= env.engine->debugInfo(id).value(QStringLiteral("judge")).toString() != QLatin1String("the TTH tree");
        QList<QPair<qint64, qint64>> have;
        if (env.library->partialRanges(bySha1, &have)) {
            for (const auto &x : have) {
                offered = qMax(offered, x.second - x.first);
                for (qint64 o = x.first; o < x.second; o += 64 * 1024) {
                    const qint64 n = qMin<qint64>(64 * 1024, x.second - o);
                    const QByteArray got = env.library->read(bySha1, o, n);
                    if (!got.isEmpty() && got != data.mid(o, got.size())) wrongOffered += got.size();
                }
            }
        }
        const TransferState s = env.info(id).state;
        return s == TransferState::Completed || s == TransferState::Error;
    }, 120000);
    const TransferInfo t = env.info(id);
    const QHash<QString, SourceFacts> f = sourceFacts(env, id);
    qInfo("candidate's hash and the judge: largest range offered under the chosen SHA-1 %lld, bytes of the other file offered "
          "under it %lld, another judge seen %d, strikes: other %d (banned %d), honest %d, candidate %d, state %d (%s)",
          static_cast<long long>(offered), static_cast<long long>(wrongOffered), int(otherJudge), f.value(QStringLiteral("otherpeer")).strikes,
          int(f.value(QStringLiteral("otherpeer")).banned), f.value(QStringLiteral("honestpeer")).strikes,
          f.value(QStringLiteral("candpeer")).strikes, int(t.state), qPrintable(dump(t)));
    QCOMPARE(wrongOffered, qint64(0));
    QVERIFY(!otherJudge);   // the user's tiger tree judged throughout
    QVERIFY(f.value(QStringLiteral("otherpeer")).strikes > 0 || f.value(QStringLiteral("otherpeer")).banned);
    QCOMPARE(f.value(QStringLiteral("honestpeer")).strikes, 0);
    QVERIFY(!f.value(QStringLiteral("honestpeer")).banned);
    QCOMPARE(f.value(QStringLiteral("candpeer")).strikes, 0);
    QCOMPARE(t.state, TransferState::Completed);
    QCOMPARE(readFile(t.savePath), data);
}

// The user chose a file by its SHA-1 only (no tree of its own). A result row joined names an eD2k hash for it, the eD2k
// network its part hashes: they judge only provisionally. Nothing is offered before the whole file is proved; with the file's true set
// the download completes as before; with the set of another file (its last part differs) whose source sends that part,
// the whole file fails its SHA-1: the set and its hash are dropped, nobody else is blamed for that round, the download
// completes with the true file
void TstEngineTthClaim::learnedSetJudgesOnlyProvisionally_data()
{
    QTest::addColumn<bool>("trueSet");
    QTest::newRow("the file's set") << true;
    QTest::newRow("another file's set") << false;
}

void TstEngineTthClaim::learnedSetJudgesOnlyProvisionally()
{
    QFETCH(bool, trueSet);
    Env env(QStringLiteral("tthclaim-learnedset"), true);
    LogSeen log;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const qint64 P = 9728000;
    const QByteArray data = randomBytes(2 * P + 600 * 1000, 6251);
    QByteArray fake = data;
    fake.replace(2 * P, data.size() - 2 * P, randomBytes(data.size() - 2 * P, 6252));
    const QByteArray &named = trueSet ? data : fake;
    const FileHashes chosen = hashesOf(data, 1);
    SourceConfig honest, more;
    honest.data = data;
    honest.bytesPerSec = 1 << 20;
    more.data = fake;
    more.bytesPerSec = 4 << 20;
    more.avail << qMakePair(2 * P, qint64(fake.size()));
    const SearchSource sh = ov->addSource(QStringLiteral("ovl://198.51.100.70/f"), honest, QStringLiteral("honestpeer"));
    const SearchSource sm = ed->addSource(QStringLiteral("ed2k://198.51.100.71/f"), more, QStringLiteral("otherpeer"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 15.bin"), data, chosen, {sh}));
    QVERIFY(!id.isEmpty());
    FileHashes said;
    said.ed2k = hashesOf(named, 2).ed2k;
    DownloadRequest join = req(QStringLiteral("Sample Show 15.bin"), data, chosen, {});   // a result row joined: learned on the way
    join.hashes.ed2k = said.ed2k;
    QCOMPARE(env.engine->download(join), id);
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).hashes.ed2k == said.ed2k, 10000);
    ed->emitHashSet(id, QStringLiteral("ed2k-parts"), P, ed2kParts(named));
    if (!trueSet) ed->emitSources(id, {sm});
    FileHashes bySha1;
    bySha1.sha1 = chosen.sha1;
    FileHashes byEd2k;
    byEd2k.ed2k = said.ed2k;
    qint64 offered = 0;
    bool provisional = false;
    (void)QTest::qWaitFor([&] {
        const TransferInfo t = env.info(id);
        if (t.state != TransferState::Completed) {
            provisional |= env.engine->debugInfo(id).value(QStringLiteral("judge")).toString() == QLatin1String("eD2k part hashes (not confirmed yet)");
            for (const FileHashes &h : {bySha1, byEd2k}) {
                QList<QPair<qint64, qint64>> have;
                if (env.library->partialRanges(h, &have)) for (const auto &x : have) offered = qMax(offered, x.second - x.first);
            }
        }
        return t.state == TransferState::Completed || t.state == TransferState::Error;
    }, 150000);
    const TransferInfo t = env.info(id);
    const QHash<QString, SourceFacts> f = sourceFacts(env, id);
    qInfo("learned set (%s): provisional %d, offered before the end %lld, honest strikes %d banned %d, state %d (%s)",
          trueSet ? "true" : "false", int(provisional), static_cast<long long>(offered), f.value(QStringLiteral("honestpeer")).strikes,
          int(f.value(QStringLiteral("honestpeer")).banned), int(t.state), qPrintable(dump(t)));
    QVERIFY(provisional);
    QCOMPARE(offered, qint64(0));
    QVERIFY(!f.value(QStringLiteral("honestpeer")).banned);
    QCOMPARE(f.value(QStringLiteral("honestpeer")).strikes, 0);   // nobody is struck on a learned set's word
    QCOMPARE(t.state, TransferState::Completed);
    QCOMPARE(readFile(t.savePath), data);
    if (!trueSet) {
        QVERIFY(LogSeen::any("dropping the provisional ed2k hash set"));
        QVERIFY(LogSeen::any("nobody is blamed for this round"));   // the one free round covers the refetch
        QVERIFY(t.hashes.ed2k != said.ed2k);
        QVERIFY(f.value(QStringLiteral("otherpeer")).banned);         // a source of the other file's hash
    }
}

// The user chose a file by its eD2k hash; a result row joined adds kinds (learned on the way): an MD5 nothing computes
// at the end ("Verify completed files" off: the library reads the finished file, and its hashing has no MD5), or a SHA-1
// of another file, which the library's read contradicts. After the end the links and the download's hashes for others
// name the eD2k hash and what the read computed, never the MD5 nobody computed, never the false SHA-1 (dropped)
void TstEngineTthClaim::finishedFileNamesOnlyWhatItsReadComputed_data()
{
    QTest::addColumn<bool>("falseSha1");
    QTest::newRow("an MD5 nothing computed") << false;
    QTest::newRow("a SHA-1 the read contradicts") << true;
}

void TstEngineTthClaim::finishedFileNamesOnlyWhatItsReadComputed()
{
    QFETCH(bool, falseSha1);
    Env env(QStringLiteral("tthclaim-proven"), true);
    env.settings.setValue(QString(keys::transfers::VerifyCompleted), false);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    const qint64 P = 9728000;
    const QByteArray data = randomBytes(P + 4321, 6281);
    SourceConfig c;
    c.data = data;
    c.hashSet = ed2kParts(data);
    c.bytesPerSec = 2 << 20;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k-peer://192.0.2.41:4662"), c, QStringLiteral("edpeer"));
    env.engineUp();
    const FileHashes own = hashesOf(data, 2);
    const QString id = env.engine->download(req(QStringLiteral("Sample Show 22.bin"), data, own, {s}));
    QVERIFY(!id.isEmpty());
    DownloadRequest join = req(QStringLiteral("Sample Show 22.bin"), data, own, {});
    const QByteArray md5 = QCryptographicHash::hash(data, QCryptographicHash::Md5);
    const QByteArray badSha1 = QCryptographicHash::hash(QByteArray("Sample Show"), QCryptographicHash::Sha1);
    if (falseSha1) join.hashes.sha1 = badSha1;
    else join.hashes.md5 = md5;
    QCOMPARE(env.engine->download(join), id);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(dump(env.info(id))));
    const QByteArray goodSha1 = QCryptographicHash::hash(data, QCryptographicHash::Sha1);
    // the library's read of the finished file comes after the completion
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("proven")).toMap().contains(QStringLiteral("sha1")), 30000);
    int withEd2k = 0, withMd5 = 0, withBad = 0, withGood = 0;
    for (const FileHashes &h : ov->publishedLinks) {
        withEd2k += h.ed2k == own.ed2k;
        withMd5 += !h.md5.isEmpty();
        withBad += h.sha1 == badSha1;
        withGood += h.sha1 == goodSha1;
    }
    HashLinksDao links(env.db.get());
    const FileHashes kept = links.expand(own);
    const TransferInfo t = env.info(id);
    qInfo("after the end (%s): links with the eD2k hash %d, with an MD5 %d, with the false SHA-1 %d, with the file's %d; kept "
          "link md5 %d sha1 %s; sha1 now %s",
          falseSha1 ? "false SHA-1" : "MD5", withEd2k, withMd5, withBad, withGood, int(!kept.md5.isEmpty()),
          kept.sha1.toHex().constData(), t.hashes.sha1.toHex().constData());
    QVERIFY(withEd2k > 0);
    QCOMPARE(withMd5, 0);
    QCOMPARE(withBad, 0);
    QVERIFY(withGood > 0);   // what the read computed
    QVERIFY(kept.md5.isEmpty());
    QVERIFY(kept.sha1 != badSha1);
    if (falseSha1) QCOMPARE(t.hashes.sha1, goodSha1);   // the learned one the read contradicts is dropped
}

QTEST_GUILESS_MAIN(TstEngineTthClaim)
#include "tst_engine_tthclaim.moc"
