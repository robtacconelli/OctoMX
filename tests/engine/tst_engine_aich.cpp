// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine tests: [aich-616] AICH recovery of an eD2k part that failed its MD4 check. With a trusted AICH root a
// source that said that root is asked for the part's recovery data, the data is checked against the root, the blocks
// of the part on the disk that match their proven hashes are kept, only the others are fetched again; the part is then
// checked by its MD4 hash as before. Without a trusted root, a source to ask or data the root proves: the whole part
// again (the behaviour before). Every row prints what was downloaded again.
#include <QtCore/QCborValue>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QRandomGenerator>
#include <QtCore/QRegularExpression>
#include <QtCore/QThreadPool>
#include <QtCore/QtEndian>
#include <QtSql/QSqlQuery>
#include <QtTest/QTest>

#include "core/engine/part_store.h"
#include "engine_env.h"
#include "mx/trash.h"
#include "mxhash/aich.h"
#include "mxhash/ed2k.h"

using namespace mx;
using namespace mx::etest;
using mx::hash::AichHasher;

namespace {
constexpr qint64 P = hash::Ed2kHasher::PartSize;
constexpr qint64 B = AichHasher::BlockSize;

// the AICH tree of a file: its root, every part's hash, every part's block hashes
struct AichTree {
    QByteArray root;
    QList<QByteArray> parts;
    QList<QList<QByteArray>> blocks;
};

QList<QList<QByteArray>> splitBlocks(qint64 size, const QList<QByteArray> &all)
{
    QList<QList<QByteArray>> out;
    qsizetype at = 0;
    for (qint64 s = 0; s < qMax<qint64>(size, 1); s += P) {
        const qint64 n = (qMin(P, size - s) + B - 1) / B;
        out << all.mid(at, n);
        at += n;
    }
    return out;
}

AichTree aichOf(const QByteArray &data)
{
    AichHasher a;
    a.update(data);
    AichTree t;
    t.root = a.finish();
    t.parts = a.partHashes();
    t.blocks = splitBlocks(data.size(), a.blockHashes());
    return t;
}

// what an honest eMule client answers for `part` (AichHasher::partRecoveryData is byte-for-byte eMule's, 6.15
// revAichWireEmule), as RangeSource::askAichRecovery delivers it: 4-byte big-endian identifier + 20-byte hash
QList<QByteArray> entriesOf(qint64 size, qint64 part, const AichTree &t)
{
    QByteArray root;
    const QList<AichHasher::RecoveryHash> rec = AichHasher::partRecoveryData(size, part, t.parts, t.blocks.value(part), &root);
    QList<QByteArray> out;
    for (const AichHasher::RecoveryHash &r : rec) {
        QByteArray e(4, '\0');
        qToBigEndian<quint32>(r.ident, e.data());
        out << e + r.hash;
    }
    return out;
}

DownloadRequest req(const QString &name, qint64 size, const FileHashes &h, const QList<SearchSource> &src)
{
    DownloadRequest r;
    r.name = name;
    r.size = size;
    r.hashes = h;
    r.sources = src;
    return r;
}

qint64 served(TestPlugin *p)
{
    qint64 n = 0;
    for (const auto &s : p->stats) n += s->served;
    return n;
}

struct SrcInfo { bool banned = false; int strikes = 0; int naRefused = 0; };
SrcInfo srcInfo(const QVariantMap &dbg, const QString &needle)
{
    SrcInfo r;
    for (const QVariant &v : dbg.value(QStringLiteral("sources")).toList()) {
        const QVariantMap m = v.toMap();
        if (!m.value(QStringLiteral("key")).toString().contains(needle)) continue;
        r.banned = m.value(QStringLiteral("banned")).toBool();
        r.strikes = m.value(QStringLiteral("strikes")).toInt();
        r.naRefused = m.value(QStringLiteral("naRefused")).toInt();   // [aich-617] r4
    }
    return r;
}

QList<qint64> asked(TestPlugin *p, const QString &uri)
{
    QList<qint64> out;
    for (const auto &s : p->stats) if (s->uri == uri) out += s->aichAsked;
    return out;
}

// [aich-616] macfix change what a source does from now on (its open connection and its next opening) once the test has
// seen what it waits for, so that no timer decides the order of what a row needs; availability: tell the download
void changeSource(TestPlugin *p, const QString &uri, const std::function<void(SourceConfig &)> &f, bool availability)
{
    f(p->configs[uri]);
    const QSet<TestSource *> live = TestSource::alive;
    for (TestSource *src : live) {
        if (!TestSource::alive.contains(src) || src->descriptor().uri != uri) continue;
        f(src->cfg);
        if (availability) emit src->availabilityChanged();
    }
}

// MX_AICH_RED=1: the rows run with recovery switched off (aichMaxAsks 0: the behaviour before 6.16) and must fail
bool redRun() { return qEnvironmentVariableIntValue("MX_AICH_RED") == 1; }

void tune(Env &env)
{
    env.tuning.aichWaitMs = 2500;
    env.tuning.aichConnectWaitMs = 4000;   // [aich-616] r2
    env.tuning.aichAnswerMs = 3000;
    if (redRun()) env.tuning.aichMaxAsks = 0;
}

void report(const char *row, qint64 size, qint64 total, const QVariantMap &dbg)
{
    qInfo("%s: %lld bytes served for a %lld-byte file: %lld downloaded again; unit failures %d, AICH recoveries %d, kept %lld, "
          "fetched again by AICH %lld, recovery data not proven from %d source(s), AICH off %d (+10 per part off)",
          row, total, size, total - size, dbg.value(QStringLiteral("unitFailures")).toInt(), dbg.value(QStringLiteral("aichRecoveries")).toInt(),
          dbg.value(QStringLiteral("aichKeptBytes")).toLongLong(), dbg.value(QStringLiteral("aichRefetchBytes")).toLongLong(),
          dbg.value(QStringLiteral("aichBadFrom")).toInt(), int(dbg.value(QStringLiteral("aichOff")).toBool()) + 10 * dbg.value(QStringLiteral("aichOffSwitched")).toInt());
}
} // namespace

class TstEngineAich : public QObject {
    Q_OBJECT
    void revR3PartialHolderStruck(bool withRoot);   // [rev-aich-616] r3 reviewer
private slots:
    void initTestCase() { QVERIFY2(trash::redirected(), "MX_OS_ROOT must point into the build tree"); }
    void oneBadBlock();
    void severalBadBlocks();
    void noTrustedRoot();
    void answerNotProven();
    void hostileOversizedAnswer();
    void noSourceCanAnswer();
    void lastShortPart();
    void singlePartFile();
    void mostlyBadSenderBanned();
    void otherNetworkSentTheBadBlock();
    void wrongRootNeverKeepsWrongBytes();
    void restartWhileWaiting();
    void pauseWhileWaiting();
    void restartAfterRecovery();
    void above4GiB();
    void frozenPartStore();
    void revWrongRootPoisonerBansHonest();   // [rev-aich-616] reviewer
    void revPoisonerEveryPart();             // [rev-aich-616] reviewer
    void revKillInsideRecovery();            // [rev-aich-616] reviewer
    void revOnlySourceAlwaysBad();           // [rev-aich-616] reviewer
    void revR2OwnerTimesOutDeliversLate();   // [rev-aich-616] r2 reviewer
    void revR2PoisonerRepoisonsRefetch();    // [rev-aich-616] r2 reviewer
    void keptFailMixedSenders();             // [aich-616] r3
    void staleKeptMark();
    void keptBlocksFailAgain();              // [aich-616] r2
    void staleAichState();                   // [aich-616] r2
    void revR3CandidateBannedThroughWrongRoot();   // [rev-aich-616] r3 reviewer
    void revR3LiarAloneHolderSwitchesOff();        // [rev-aich-616] r3 reviewer
    void revR3PartialHolderNoAich();               // [rev-aich-616] r3 reviewer
    void revR3Fuzz();                              // [rev-aich-616] r3 reviewer
    void strikeRaceHonestNotBanned();        // [aich-616] r4
    void strikeRaceWithoutRoot();
    void againTwoSendersNobodyBanned();
    void revR4OffThenOneTransferError();     // [rev-aich-616] r4 reviewer
    void noRootTransferErrorStruckNotBanned();   // [aich-617]
    void asksBounded();
    void restartAsksBounded();
    void restartRemembersPartOff();
    void restartKeptNeedsProof();
    void restartKeepsBlackBox();
    void revA7FastPoisonerNoRoot();          // [rev-aich-617] reviewer
    void revA7UnverifiablePartEnds();        // [rev-aich-617] reviewer
    void revA7KillAtStage_data();            // [rev-aich-617] reviewer
    void revA7KillAtStage();                 // [rev-aich-617] reviewer
    void revA7CraftedState();                // [rev-aich-617] reviewer
    void revA7ClaimerHoldsIsolatedPart();    // [rev-aich-617] reviewer
    void revA7UnverifiableAcrossRestart();   // [rev-aich-617] reviewer
    void revR2PoisonerShedsOwnership_data();   // [rev-aich-617 r2] reviewer
    void revR2PoisonerShedsOwnership();        // [rev-aich-617 r2] reviewer
    void revR3ShedByDisconnect_data();         // [rev-aich-617 r3] reviewer
    void revR3ShedByDisconnect();              // [rev-aich-617 r3] reviewer
    void revR3MarkedOnlyHolderEnds();          // [rev-aich-617 r3] reviewer
    void revR3OppositeLiesBeforeFailure();     // [rev-aich-617 r3] reviewer
    void revR3TimeoutWalkEdges_data();         // [rev-aich-617 r3] reviewer
    void revR3TimeoutWalkEdges();              // [rev-aich-617 r3] reviewer
    void revR3SybilGiversInTurn_data();        // [rev-aich-617 r3] reviewer
    void revR3SybilGiversInTurn();             // [rev-aich-617 r3] reviewer
    void revR4HonestMarkedThenGiver();         // [rev-aich-617 r4] reviewer
    void revR4RefuserRates();                  // [rev-aich-617 r4] reviewer
    void revR4HonestPathNoSplit();             // [rev-aich-617 r4] reviewer
    void revR4OwnCloseMarksNothing();          // [rev-aich-617 r4] reviewer
    void collusionHonestMarkedOnce_data();     // [aich-617] r5
    void collusionHonestMarkedOnce();          // [aich-617] r5
    void timeoutMarksOnlyItsUnit();            // [aich-617] r5
    void oppositeLiesFindTheEdge();            // [aich-617] r5
    void refusersLeaveHonestNormal();          // [aich-617] r5
    void refuserLeftOutWhileOffered();         // [aich-617] r5
    void offeringNeedsReadyTrustedUnpaused_data();   // [aich-617] r5
    void offeringNeedsReadyTrustedUnpaused();  // [aich-617] r5
    void announcerKeepsNobodyOut();            // [aich-617] r5
    void alternatorNotAskedInAStorm();         // [aich-617] r5
    void refusedSetBound();                    // [aich-617] r5
    void restartIsolatesFirst();               // [aich-617] r5
    void revR4StraddleTime_data();             // [rev-aich-617 r4] reviewer
    void revR4StraddleTime();                  // [rev-aich-617 r4] reviewer
    void revR5PartialGiverHonestMarked_data(); // [rev-aich-617 r5] reviewer
    void revR5PartialGiverHonestMarked();      // [rev-aich-617 r5] reviewer
    void revR5GiveBackHoldsIsolated();         // [rev-aich-617 r5] reviewer
    void waiterHoldsNothingBack_data();        // [aich-617] r6
    void waiterHoldsNothingBack();             // [aich-617] r6
    void waiterNoOwnerAgain();                 // [aich-617] r6
    void giveBackNoWholeHolder();              // [aich-617] r6
    void colludersGiveUpInTurn();              // [aich-617] r3
    void laggingHolderComesBack();             // [aich-617] r3
    void bothGiveUpNoThird();                  // [aich-617] r3
    void timeoutInLastPart();                  // [aich-617] r3
    void naGivesUpOnlyTheUnitAsked();          // [aich-617] r4
    void droppedOnlyHolderComesBack_data();    // [aich-617] r4
    void droppedOnlyHolderComesBack();         // [aich-617] r4
    void pauseResumeKeepsIsolated();           // [aich-617] r4
    void oppositeLiesThreeSources();           // [aich-617] r4
    void refuserNotAskedInAStorm();            // [aich-617] r4
    void refuserAskedAgainAfterMapChange();    // [aich-617] r4
    void refusedOnlyHolderAskedAgain();        // [aich-617] r4
    void refusedByteNotAskedAgain();           // [aich-617] r4
    void mixedNetworksNoSplit();               // [aich-617] r4
    void untrustedHolderKeepsNobodyOut();      // [aich-617] r4
    void twoFailuresBanByShare();              // [aich-617] r3
    void forgivenOnlyWhatWasCounted();         // [aich-617] r3
    void boxCapPerSender();                  // [aich-617] r2
    void restartKeptFailsWhileChecked();     // [aich-617] r2
    void restartWaitBothForms();             // [aich-617] r2
    void oneBadBlockNeverBans_data();        // [aich-617] r3
    void oneBadBlockNeverBans();             // [aich-617] r2
    void struckForgivenAsOften_data();       // [aich-617] r2
    void struckForgivenAsOften();            // [aich-617] r2
};

namespace {
// one eD2k source that sends `corrupt` wrong the first time; with `root` the download trusts that AICH root
struct OneSource {
    Env env;
    TestPlugin *ed = nullptr;
    QByteArray data;
    AichTree tree;
    SourceConfig cfg;
    QString uri = QStringLiteral("ed2k://alice");
    explicit OneSource(const QString &name, qint64 size, quint32 seed) : env(name)
    {
        tune(env);
        ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        data = randomBytes(size, seed);
        tree = aichOf(data);
        ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
        cfg.data = data;
        cfg.bytesPerSec = 32 << 20;
        cfg.pref = 1 << 20;
        cfg.corruptOnce = true;
        cfg.aichRoot = tree.root;
        const qint64 sz = size;
        const AichTree t = tree;
        cfg.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    }
    QString start(bool trustRoot)
    {
        const SearchSource s = ed->addSource(uri, cfg, QStringLiteral("alice"));
        env.engineUp();
        FileHashes h = hashesOf(data, 2);
        if (trustRoot) h.aich = tree.root;   // as an ed2k link's h=: trusted at once
        return env.engine->download(req(QStringLiteral("Sample Show - Episode 7.bin"), data.size(), h, {s}));
    }
};
} // namespace

// one bad block in part 1: that block is fetched again, the rest of the part is kept
void TstEngineAich::oneBadBlock()
{
    OneSource o(QStringLiteral("aich-one"), 3 * P + 4321, 6161);
    o.cfg.corrupt = {{P + 3 * B + 100, P + 3 * B + 200}};
    const QString id = o.start(true);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("one bad block", o.data.size(), total, dbg);
    QCOMPARE(asked(o.ed, o.uri), QList<qint64>{1});
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 1);
    QCOMPARE(dbg.value(QStringLiteral("aichRefetchBytes")).toLongLong(), B);
    QCOMPARE(dbg.value(QStringLiteral("aichKeptBytes")).toLongLong(), P - B);
    QCOMPARE(total - o.data.size(), B);
    // its strike for the part stays; one bad block of 158 right ones is below eMule's 32%: not banned
    QTest::qWait(300);
    const SrcInfo a = srcInfo(o.env.engine->debugInfo(id), QStringLiteral("alice"));
    QVERIFY(!a.banned);
    QCOMPARE(a.strikes, 1);
}

// three bad blocks: those three again
void TstEngineAich::severalBadBlocks()
{
    OneSource o(QStringLiteral("aich-several"), 3 * P + 4321, 6162);
    o.cfg.corrupt = {{P + 10, P + 20}, {P + 20 * B + 5, P + 20 * B + 6}, {2 * P - 30, 2 * P - 10}};   // blocks 0, 20 and 52 (short)
    const QString id = o.start(true);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("several bad blocks", o.data.size(), total, dbg);
    const qint64 lastBlock = P - 52 * B;   // 143 360
    QCOMPARE(dbg.value(QStringLiteral("aichRefetchBytes")).toLongLong(), 2 * B + lastBlock);
    QCOMPARE(total - o.data.size(), 2 * B + lastBlock);
    QTest::qWait(300);
    QVERIFY(!srcInfo(o.env.engine->debugInfo(id), QStringLiteral("alice")).banned);
}

// a sender of many bad blocks: 16 of the 31 blocks of a one-part file. eMule's count: 16 bad blocks against its 15
// right ones and the 16 it sends again, 16 / 47 = 34%, above 32%: banned once the part verifies (with 12 bad blocks,
// 12 / 43 = 28%, it would not be). The recovery keeps the 15 right ones
void TstEngineAich::mostlyBadSenderBanned()
{
    OneSource o(QStringLiteral("aich-mostlybad"), 30 * B + 777, 6175);
    for (int k = 0; k < 16; ++k) o.cfg.corrupt << qMakePair(qint64(k) * B + 5, qint64(k) * B + 6);
    const QString id = o.start(true);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("mostly bad sender", o.data.size(), total, dbg);
    QCOMPARE(total - o.data.size(), 16 * B);
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(o.env.engine->debugInfo(id), QStringLiteral("alice")).banned, 5000);
}

// without a trusted AICH root nobody is asked: the whole part again (the behaviour before). oldBehaviourNote: in the
// rows that fall back, the one source is banned by the black box as before 6.16 once the part verifies (its bytes
// are judged by the range it sent, one SHA-1 for the part); the bad block is in the last whole part so that the rest
// of the file is there by then
void TstEngineAich::noTrustedRoot()
{
    OneSource o(QStringLiteral("aich-noroot"), 3 * P + 4321, 6163);
    o.cfg.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};   // the last whole part (see oldBehaviourNote)
    const QString id = o.start(false);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("no trusted root", o.data.size(), total, dbg);
    QVERIFY(asked(o.ed, o.uri).isEmpty());
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 0);
    QCOMPARE(total - o.data.size(), P);
}

// recovery data the root does not prove (one sibling hash changed): not used, that source is not asked again (and not
// banned for it); a second source's data is proven and used
void TstEngineAich::answerNotProven()
{
    OneSource o(QStringLiteral("aich-notproven"), 3 * P + 4321, 6164);
    o.cfg.corrupt = {{P + 7 * B, P + 7 * B + 1}};
    o.cfg.aichRoot.clear();   // the corrupting source does not do AICH
    const qint64 sz = o.data.size();
    const AichTree t = o.tree;
    SourceConfig liar, honest;
    liar.data = honest.data = o.data;
    liar.aichRoot = honest.aichRoot = o.tree.root;
    liar.queuedMs = honest.queuedMs = 600000;   // queued: they send no data, they can be asked
    // [aich-616] r2 it said the root at once, it can be asked later: the liar is asked first, then the part waits for the
    // honest one (a source that said the root may connect). [aich-616] macfix "later" is once the liar was asked, not a
    // time: on a slow machine the part could fail after the 2.5 s the row used to give, and either could be asked first
    honest.aichAfterMs = 24 * 3600 * 1000;
    liar.aichAnswer = [sz, t](qint64 part) {
        QList<QByteArray> e = entriesOf(sz, part, t);
        e[0][10] = char(e[0][10] ^ 1);
        return e;
    };
    honest.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    const SearchSource sl = o.ed->addSource(QStringLiteral("ed2k://liar"), liar, QStringLiteral("liar"));
    const SearchSource sh = o.ed->addSource(QStringLiteral("ed2k://honest"), honest, QStringLiteral("honest"));
    const SearchSource sa = o.ed->addSource(o.uri, o.cfg, QStringLiteral("alice"));
    o.env.engineUp();
    FileHashes h = hashesOf(o.data, 2);
    h.aich = o.tree.root;
    const QString id = o.env.engine->download(req(QStringLiteral("Sample Show - Episode 8.bin"), o.data.size(), h, {sa, sl, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(!asked(o.ed, QStringLiteral("ed2k://liar")).isEmpty(), 60000);
    changeSource(o.ed, QStringLiteral("ed2k://honest"), [](SourceConfig &c) { c.aichAfterMs = 0; }, false);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("answer not proven, then a proven one", o.data.size(), total, dbg);
    QCOMPARE(asked(o.ed, QStringLiteral("ed2k://liar")), QList<qint64>{1});
    QCOMPARE(asked(o.ed, QStringLiteral("ed2k://honest")), QList<qint64>{1});
    QCOMPARE(dbg.value(QStringLiteral("aichBadFrom")).toInt(), 1);
    QVERIFY(!srcInfo(dbg, QStringLiteral("liar")).banned);
    QCOMPARE(srcInfo(dbg, QStringLiteral("liar")).strikes, 0);
    QCOMPARE(dbg.value(QStringLiteral("aichRefetchBytes")).toLongLong(), B);
    QCOMPARE(total - o.data.size(), B);
}

// an answer of 600 entries (and one of a wrong entry size): refused before anything is checked; the whole part again
void TstEngineAich::hostileOversizedAnswer()
{
    OneSource o(QStringLiteral("aich-hostile"), 3 * P + 4321, 6165);
    o.cfg.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};   // the last whole part (see oldBehaviourNote)
    int calls = 0;
    o.cfg.aichAnswer = [&calls](qint64) {
        ++calls;
        QList<QByteArray> e;
        for (int k = 0; k < 600; ++k) e << QByteArray(24, char(k));
        return e;
    };
    const QString id = o.start(true);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("oversized answer", o.data.size(), total, dbg);
    QCOMPARE(calls, 1);
    QCOMPARE(dbg.value(QStringLiteral("aichBadFrom")).toInt(), 1);
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 0);
    QCOMPARE(total - o.data.size(), P);
}

// a trusted root, but no source said it: nobody is asked, and (r2) the recovery is given up at once, as eMule does
// (PartFile.cpp:6126), not after a wait: with both waits ten minutes long the file still ends within 20 s
void TstEngineAich::noSourceCanAnswer()
{
    OneSource o(QStringLiteral("aich-nosource"), 3 * P + 4321, 6166);
    o.cfg.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};   // the last whole part (see oldBehaviourNote)
    o.cfg.aichRoot = QByteArray(20, '\x42');   // another root
    o.env.tuning.aichWaitMs = o.env.tuning.aichConnectWaitMs = 600000;
    const QString id = o.start(true);
    QVERIFY2(o.env.waitDone(id, 20000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("no source to ask", o.data.size(), total, dbg);
    QVERIFY(asked(o.ed, o.uri).isEmpty());
    QCOMPARE(total - o.data.size(), P);
}

// the last part is short (two blocks and 5 000 bytes): its short last block alone again
void TstEngineAich::lastShortPart()
{
    OneSource o(QStringLiteral("aich-last"), 2 * P + 2 * B + 5000, 6167);
    o.cfg.corrupt = {{2 * P + 2 * B + 4000, 2 * P + 2 * B + 4001}};
    const QString id = o.start(true);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("last short part", o.data.size(), total, dbg);
    QCOMPARE(asked(o.ed, o.uri), QList<qint64>{2});
    QCOMPARE(dbg.value(QStringLiteral("aichRefetchBytes")).toLongLong(), qint64(5000));
    QCOMPARE(total - o.data.size(), qint64(5000));
}

// a file of one part: the root is the tree of its blocks; one block again
void TstEngineAich::singlePartFile()
{
    OneSource o(QStringLiteral("aich-single"), 30 * B + 777, 6168);
    o.cfg.corrupt = {{2 * B + 9, 2 * B + 10}};
    const QString id = o.start(true);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("single part", o.data.size(), total, dbg);
    QCOMPARE(asked(o.ed, o.uri), QList<qint64>{0});
    QCOMPARE(total - o.data.size(), B);
}

// the bad block came from an HTTP source: judged by the AICH tree as any byte; only the eD2k source is asked. The black
// box proves the HTTP source sent one bad block of the about 26 it sent in the part: below eMule's 32%, it keeps its
// strike and is not banned; the eD2k source is not blamed
void TstEngineAich::otherNetworkSentTheBadBlock()
{
    Env env(QStringLiteral("aich-othernet"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * P + 4321, 6169);
    const AichTree t = aichOf(data);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig e, w;
    e.data = w.data = data;
    e.pref = w.pref = 1 << 20;
    e.bytesPerSec = 16 << 20;
    w.bytesPerSec = 32 << 20;
    // the web source takes the first half of part 1 first: [aich-616] macfix the eD2k source holds it only once the web
    // source sent it (before: it was queued for 1.2 s, which a slow machine may not beat)
    e.avail = {{0, P}, {P + P / 2, qint64(data.size())}};
    e.aichRoot = t.root;
    const qint64 sz = data.size();
    e.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    w.avail = {{P, P + P / 2}};
    w.corrupt = {{P + 5 * B + 1, P + 5 * B + 2}};
    w.corruptOnce = true;
    const SearchSource se = ed->addSource(QStringLiteral("ed2k://emule"), e, QStringLiteral("emule"));
    const SearchSource sw = http->addSource(QStringLiteral("http://web/f"), w);
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = t.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 9.bin"), data.size(), h, {se, sw}));
    QTRY_VERIFY_WITH_TIMEOUT(http->served(QStringLiteral("http://web/f")) >= P / 2, 60000);
    changeSource(ed, QStringLiteral("ed2k://emule"), [](SourceConfig &c) { c.avail.clear(); }, true);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    const qint64 total = served(ed) + served(http);
    report("bad block from another network", data.size(), total, dbg);
    QCOMPARE(asked(ed, QStringLiteral("ed2k://emule")), QList<qint64>{1});
    QCOMPARE(dbg.value(QStringLiteral("aichRefetchBytes")).toLongLong(), B);
    QCOMPARE(total - data.size(), B);
    QTest::qWait(300);
    const QVariantMap after = env.engine->debugInfo(id);
    QVERIFY(!srcInfo(after, QStringLiteral("web")).banned);
    QCOMPARE(srcInfo(after, QStringLiteral("web")).strikes, 1);
    QVERIFY(!srcInfo(after, QStringLiteral("emule")).banned);
    QCOMPARE(srcInfo(after, QStringLiteral("emule")).strikes, 0);
}

// the trusted root is wrong (an ed2k link whose h= is the root of a copy that differs in one block, the block this
// source sends): its recovery data is proven by that root and every block matches it, while the MD4 part hash says the
// part is bad. Nothing is kept on the root's word: the whole part again, AICH off for the download, the file right
void TstEngineAich::wrongRootNeverKeepsWrongBytes()
{
    Env env(QStringLiteral("aich-wrongroot"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6170);
    QByteArray other = data;
    for (qint64 k = P + 4 * B; k < P + 4 * B + 50; ++k) other[int(k)] = char(other.at(int(k)) ^ 0x77);
    const AichTree wrong = aichOf(other);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig m, g;
    m.data = other;   // the copy of the root's maker
    g.data = data;
    m.pref = g.pref = 1 << 20;
    m.bytesPerSec = g.bytesPerSec = 32 << 20;
    m.aichRoot = wrong.root;
    const qint64 sz = data.size();
    m.aichAnswer = [sz, wrong](qint64 part) { return entriesOf(sz, part, wrong); };
    // [aich-617] "good" sends nothing until the maker's copy of part 1 failed and its recovery found every block matching
    // the root (before: queued for 2.5 s, which the maker's whole file had to beat)
    g.stallAfterBytes = true;
    g.stallAt = 0;
    const SearchSource sm = ed->addSource(QStringLiteral("ed2k://maker"), m, QStringLiteral("maker"));
    const SearchSource sg = ed->addSource(QStringLiteral("ed2k://good"), g, QStringLiteral("good"));
    env.engineUp();
    env.tuning.requestTimeoutMs = 3000;
    FileHashes h = hashesOf(data, 2);
    h.aich = wrong.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 10.bin"), data.size(), h, {sm, sg}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("aichOff")).toBool(), 60000);
    changeSource(ed, QStringLiteral("ed2k://good"), [](SourceConfig &c) { c.stallAfterBytes = false; }, true);
    // every part verifies by its MD4 hash; the whole-file check against the (wrong) root then stops the download, as
    // before 6.16: the part file holds the right bytes, nothing of the root's copy
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == data.size(), 90000);
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).statusText.contains(QStringLiteral("Mismatch")), 30000);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("wrong trusted root", data.size(), served(ed), dbg);
    QVERIFY(dbg.value(QStringLiteral("aichOff")).toBool());
    QCOMPARE(dbg.value(QStringLiteral("aichKeptBytes")).toLongLong(), qint64(0));
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 0);
    env.engineDown(true);
    const QString part = dbg.value(QStringLiteral("partPath")).toString();
    QVERIFY(!part.isEmpty());
    QCOMPARE(readFile(part).left(int(data.size())), data);
}

// the program stops while the asked source has not answered: the part waits for recovery data across the restart, is
// asked again, and its blocks are kept
void TstEngineAich::restartWhileWaiting()
{
    OneSource o(QStringLiteral("aich-restart1"), 3 * P + 4321, 6171);
    o.cfg.corrupt = {{P + 3 * B + 100, P + 3 * B + 200}};
    o.cfg.aichSilent = true;
    o.env.tuning.aichAnswerMs = 600000;
    const QString id = o.start(true);
    QTRY_VERIFY_WITH_TIMEOUT(!asked(o.ed, o.uri).isEmpty(), 30000);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == o.data.size() - P, 30000);
    QCOMPARE(o.env.engine->debugInfo(id).value(QStringLiteral("aichRecovering")).toInt(), 1);
    const qint64 before = served(o.ed);
    o.env.engineDown(true);
    o.ed->configs[o.uri].aichSilent = false;
    o.ed->configs[o.uri].corruptOnce = false;
    o.ed->configs[o.uri].corrupt.clear();
    o.env.tuning.aichAnswerMs = 3000;
    o.env.engineUp();
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("restart while waiting for the answer", o.data.size(), total, dbg);
    QCOMPARE(before, o.data.size());
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 1);
    QCOMPARE(total - o.data.size(), B);
}

// the download is paused while the asked source has not answered: the part stays frozen (the store is kept), the
// source closed by the pause may be asked again after the resume, and the blocks are kept
void TstEngineAich::pauseWhileWaiting()
{
    OneSource o(QStringLiteral("aich-pause"), 3 * P + 4321, 6176);
    o.cfg.corrupt = {{P + 3 * B + 100, P + 3 * B + 200}};
    o.cfg.aichSilent = true;
    o.env.tuning.aichAnswerMs = 600000;
    const QString id = o.start(true);
    QTRY_VERIFY_WITH_TIMEOUT(!asked(o.ed, o.uri).isEmpty(), 30000);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == o.data.size() - P, 30000);
    o.env.engine->pause(id);
    QTest::qWait(2500);   // a few ticks while paused: the recovery waits, nothing is fetched
    QVariantMap dbg = o.env.engine->debugInfo(id);
    QCOMPARE(dbg.value(QStringLiteral("aichRecovering")).toInt(), 1);
    QCOMPARE(dbg.value(QStringLiteral("held")).toLongLong(), o.data.size() - P);
    o.ed->configs[o.uri].aichSilent = false;
    o.ed->configs[o.uri].corrupt.clear();
    o.env.engine->resume(id);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("pause while waiting for the answer", o.data.size(), total, dbg);
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 1);
    QCOMPARE(total - o.data.size(), B);
}

// the program stops after the recovery kept the part's good blocks, before the bad one came again: the kept blocks are
// in the record, only the bad block is fetched after the restart
void TstEngineAich::restartAfterRecovery()
{
    OneSource o(QStringLiteral("aich-restart2"), 3 * P + 4321, 6172);
    o.cfg.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};   // the last whole part: the file is sent once before
    o.cfg.stallAfterBytes = true;   // it sends the file once, then nothing
    o.cfg.stallAt = o.data.size();
    const QString id = o.start(true);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("aichRecoveries")).toInt() == 1, 30000);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("held")).toLongLong() == o.data.size() - B, 10000);
    QTest::qWait(1500);   // the kept blocks are synced and the record stored
    o.env.engineDown(true);
    o.ed->configs[o.uri].stallAfterBytes = false;
    o.ed->configs[o.uri].corrupt.clear();   // a new TestSource would send the range wrong once more
    const qint64 before = served(o.ed);
    o.env.engineUp();
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("restart after the recovery", o.data.size(), total, dbg);
    QCOMPARE(before, o.data.size());
    QCOMPARE(total - before, B);
}

// a file above 4 GiB (generated: zeros, and random bytes in part 450 at 4.38 GB); the source has only that part. One bad
// block in it: that block again, the part verifies
void TstEngineAich::above4GiB()
{
    Env env(QStringLiteral("aich-large"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const qint64 size = 460 * P + 12345, T = 450;
    QVERIFY(T * P > (qint64(1) << 32));
    const QByteArray partT = randomBytes(P, 6173);
    // part hashes: MD4 and AICH of a zero part once, part T, the short last part
    const QByteArray zeroPart(int(P), '\0');
    const QByteArray md4Zero = hash::Md4::hash(zeroPart), md4T = hash::Md4::hash(partT), md4Last = hash::Md4::hash(QByteArray(12345, '\0'));
    QList<QByteArray> md4s;
    for (qint64 p = 0; p < 461; ++p) md4s << (p == T ? md4T : p == 460 ? md4Last : md4Zero);
    auto blocksOf = [](const QByteArray &d) {
        AichHasher a;
        a.update(d);
        a.finish();
        return a.blockHashes();
    };
    const QList<QByteArray> zeroBlocks = blocksOf(zeroPart), tBlocks = blocksOf(partT), lastBlocks = blocksOf(QByteArray(12345, '\0'));
    QList<QList<QByteArray>> perPart;
    for (qint64 p = 0; p < 461; ++p) perPart << (p == T ? tBlocks : p == 460 ? lastBlocks : zeroBlocks);
    AichTree tree;
    tree.root = AichHasher::rootFromBlocks(perPart, size, &tree.parts);
    tree.blocks = perPart;
    QCOMPARE(tree.parts.size(), 461);
    ed->hashSetOnFind << qMakePair(P, md4s);
    SourceConfig c;
    c.genSize = size;
    c.gen = [partT](qint64 off, qint64 len) {
        QByteArray out(int(len), '\0');
        for (qint64 k = 0; k < len; ++k) {
            const qint64 at = off + k;
            if (at >= T * P && at < (T + 1) * P) out[int(k)] = partT.at(int(at - T * P));
        }
        return out;
    };
    c.avail = {{T * P, (T + 1) * P}};
    c.pref = 1 << 20;
    c.corrupt = {{T * P + 30 * B + 7, T * P + 30 * B + 8}};
    c.corruptOnce = true;
    c.aichRoot = tree.root;
    c.aichAnswer = [tree](qint64 part) { return entriesOf(size, part, tree); };
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://big"), c, QStringLiteral("big"));
    env.engineUp();
    FileHashes h;
    h.ed2k = hash::Ed2kHasher::fileHashFromParts(md4s);
    h.aich = tree.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Archive Large.bin"), size, h, {s}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == P, 60000);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("above 4 GiB (one part of it)", P, served(ed), dbg);
    QCOMPARE(asked(ed, QStringLiteral("ed2k://big")), QList<qint64>{T});
    QCOMPARE(dbg.value(QStringLiteral("aichRefetchBytes")).toLongLong(), B);
    QCOMPARE(served(ed), P + B);
    env.engine->cancel(id, true);
}

// the store: bytes for a frozen unit are not written, it is not fetched, reclaim takes only frozen bytes
void TstEngineAich::frozenPartStore()
{
    Env env(QStringLiteral("aich-store"));
    QThreadPool pool;
    const QString path = env.root + QStringLiteral("/store.part");
    engine::PartStore st(&pool, path, 3 * B, false);
    st.open();
    const QByteArray a = randomBytes(3 * B, 6174);
    QCOMPARE(st.deliver(0, a.left(int(B))).total(), B);
    st.freeze(B, 2 * B);
    QVERIFY(!st.fetchTarget().intersects(B, 2 * B));
    QCOMPARE(st.deliver(B, a.mid(int(B), int(B))).total(), qint64(0));   // dropped
    QCOMPARE(st.deliver(B - 10, a.mid(int(B - 10), 20)).total(), qint64(0));   // held before, frozen after
    QVERIFY(st.drain(5000));
    QCoreApplication::processEvents();
    st.reclaim(engine::RangeSet(0, 3 * B));   // only the frozen B..2B
    QVERIFY(st.held().contains(B, 2 * B));
    QVERIFY(!st.held().intersects(2 * B, 3 * B));
    st.thaw(B, 2 * B);
    QVERIFY(st.frozen().isEmpty());
    QCOMPARE(st.fetchTarget().total(), B);
    st.close();
}

// [rev-aich-616] reviewer: a link whose h= is wrong (the root of a copy W that differs from the real file in block 10 of
// part 1) and a hostile source "maker" that says W and sends a copy whose block 4 of part 1 is bad (so its part 1 fails
// MD4). Its recovery data is proven by W: block 4 matches the disk (the bad bytes are KEPT as held), block 10 does not
// (the disk has the real bytes) and is fetched again, from the honest source alone (the maker sent the file once).
// The part then fails MD4 again with one contributor in an isolated unit: who is banned? The honest source sent only
// right bytes. Then: does the download end?
void TstEngineAich::revWrongRootPoisonerBansHonest()
{
    Env env(QStringLiteral("rev-aich-wrongroot2"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6190);
    QByteArray sent = data;   // what the maker sends: block 4 of part 1 bad
    for (qint64 k = P + 4 * B; k < P + 4 * B + 50; ++k) sent[int(k)] = char(sent.at(int(k)) ^ 0x77);
    QByteArray wCopy = sent;  // the root's copy: also block 10 of part 1 differs
    for (qint64 k = P + 10 * B; k < P + 10 * B + 50; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x33);
    const AichTree w = aichOf(wCopy);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig m, g;
    m.data = sent;
    g.data = data;
    m.pref = g.pref = 1 << 20;
    m.bytesPerSec = g.bytesPerSec = 32 << 20;
    m.stallAfterBytes = true;   // the maker sends the file once
    m.stallAt = data.size();
    m.aichRoot = w.root;
    const qint64 sz = data.size();
    m.aichAnswer = [sz, w](qint64 part) { return entriesOf(sz, part, w); };
    g.queuedMs = 2500;
    const SearchSource sm = ed->addSource(QStringLiteral("ed2k://maker"), m, QStringLiteral("maker"));
    const SearchSource sg = ed->addSource(QStringLiteral("ed2k://good"), g, QStringLiteral("good"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = w.root;   // the link's wrong h=
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 40.bin"), data.size(), h, {sm, sg}));
    QElapsedTimer t;
    t.start();
    bool goodBanned = false;
    while (t.elapsed() < 40000) {
        QTest::qWait(200);
        const QVariantMap d = env.engine->debugInfo(id);
        if (srcInfo(d, QStringLiteral("good")).banned) goodBanned = true;
        if (d.value(QStringLiteral("verified")).toLongLong() == data.size()) break;
    }
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev wrong root + poisoner", data.size(), served(ed), dbg);
    const SrcInfo gi = srcInfo(dbg, QStringLiteral("good")), mi = srcInfo(dbg, QStringLiteral("maker"));
    qInfo("rev: good banned %d (seen %d) strikes %d; maker banned %d strikes %d; verified %lld of %lld; status %s", int(gi.banned),
          int(goodBanned), gi.strikes, int(mi.banned), mi.strikes, dbg.value(QStringLiteral("verified")).toLongLong(),
          qint64(data.size()), qPrintable(env.info(id).statusText));
    QVERIFY2(!goodBanned, "the honest source was banned for bytes the wrong root made us keep");
    QVERIFY2(dbg.value(QStringLiteral("verified")).toLongLong() == data.size(), "the download did not get every part verified");
}

// [rev-aich-616] reviewer: a poisoner that sends one bad block in every part of a 10-part file (always, not once) and
// an honest source. How many bad blocks does the poisoner get delivered before it is banned, is the honest source ever
// struck, and does the file finish right?
void TstEngineAich::revPoisonerEveryPart()
{
    Env env(QStringLiteral("rev-aich-poison"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const qint64 parts = 10;
    const QByteArray data = randomBytes(parts * P - 1000, 6191);
    const AichTree t = aichOf(data);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig bad, good;
    bad.data = good.data = data;
    bad.pref = good.pref = 1 << 20;
    bad.bytesPerSec = 24 << 20;
    good.bytesPerSec = 24 << 20;
    for (qint64 p = 0; p < parts; ++p) bad.corrupt << qMakePair(p * P + 7 * B + 3, p * P + 7 * B + 4);
    bad.aichRoot = good.aichRoot = t.root;
    const qint64 sz = data.size();
    bad.aichAnswer = good.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://poison"), bad, QStringLiteral("poison"));
    const SearchSource sg = ed->addSource(QStringLiteral("ed2k://honest"), good, QStringLiteral("honest"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = t.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 41.bin"), data.size(), h, {sb, sg}));
    const bool done = env.waitDone(id, 120000);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev poisoner in every part", data.size(), served(ed), dbg);
    const SrcInfo pi = srcInfo(dbg, QStringLiteral("poison")), hi = srcInfo(dbg, QStringLiteral("honest"));
    qInfo("rev: done %d; poisoner banned %d strikes %d; honest banned %d strikes %d; unit failures %d", int(done), int(pi.banned),
          pi.strikes, int(hi.banned), hi.strikes, dbg.value(QStringLiteral("unitFailures")).toInt());
    QVERIFY(done);
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(!hi.banned);
}

// [rev-aich-616] reviewer: the program is killed (no shutdown: only what was stored survives) at several moments inside
// a recovery: while the answer is on its way, right when it came (the reclaim, before its sync), and shortly after.
// Parts 0, 1 and 3 come first from "bulk" (stored by then); part 2 comes 4 s later from "late", once wrong in one block.
// After the restart the file must finish with the right bytes, and what is fetched again is at most part 2
void TstEngineAich::revKillInsideRecovery()
{
    for (const int killAfterMs : {0, 150, 290, 310, 360, 700, 1500}) {
        Env env(QStringLiteral("rev-aich-kill-%1").arg(killAfterMs));
        tune(env);
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        const QByteArray data = randomBytes(3 * P + 4321, 6192 + killAfterMs);
        const AichTree t = aichOf(data);
        ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
        SourceConfig bulk, late;
        bulk.data = late.data = data;
        bulk.pref = late.pref = 1 << 20;
        bulk.bytesPerSec = late.bytesPerSec = 32 << 20;
        bulk.avail = {{0, 2 * P}, {3 * P, data.size()}};
        late.avail = {{2 * P, 3 * P}};
        late.queuedMs = 4000;
        late.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};
        late.corruptOnce = true;
        late.aichDelayMs = 300;
        late.aichRoot = t.root;
        const qint64 sz = data.size();
        late.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
        const SearchSource sb = ed->addSource(QStringLiteral("ed2k://bulk"), bulk, QStringLiteral("bulk"));
        const SearchSource sl = ed->addSource(QStringLiteral("ed2k://late"), late, QStringLiteral("late"));
        env.engineUp();
        FileHashes h = hashesOf(data, 2);
        h.aich = t.root;
        const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 42.bin"), data.size(), h, {sb, sl}));
        QTRY_VERIFY_WITH_TIMEOUT(!asked(ed, QStringLiteral("ed2k://late")).isEmpty(), 30000);
        QTest::qWait(killAfterMs);
        const QVariantMap atKill = env.engine->debugInfo(id);
        env.engineDown(false);   // killed
        ed->configs[QStringLiteral("ed2k://late")].corrupt.clear();
        ed->configs[QStringLiteral("ed2k://late")].queuedMs = 0;
        const qint64 before = served(ed);
        env.engineUp();
        const bool done = env.waitDone(id, 60000);
        const qint64 again = served(ed) - before;
        qInfo("rev kill %d ms after the ask: recoveries at the kill %d, held %lld; after the restart %lld bytes fetched, done %d",
              killAfterMs, atKill.value(QStringLiteral("aichRecoveries")).toInt(), atKill.value(QStringLiteral("held")).toLongLong(), again,
              int(done));
        QVERIFY2(done, qPrintable(env.info(id).statusText));
        QCOMPARE(readFile(env.info(id).savePath), data);
        QVERIFY(again <= P);
        env.engineDown(true);
    }
}

// [rev-aich-616] reviewer: the only source sends one block of part 1 wrong every time (the root is right). It must be
// banned, and the bytes it costs are bounded
void TstEngineAich::revOnlySourceAlwaysBad()
{
    OneSource o(QStringLiteral("rev-aich-always"), 3 * P + 4321, 6193);
    o.cfg.corrupt = {{P + 3 * B + 100, P + 3 * B + 200}};
    o.cfg.corruptOnce = false;
    const QString id = o.start(true);
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(o.env.engine->debugInfo(id), QStringLiteral("alice")).banned, 60000);
    QTest::qWait(500);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    report("rev only source always bad", o.data.size(), served(o.ed), dbg);
    QVERIFY(served(o.ed) - o.data.size() <= 3 * P);
}

// [aich-616] r2 the reviewer's case (a link's wrong root W, a source "maker" that says W and sends one bad block of part
// 1; W differs from the file in another block of part 1): the recovery keeps maker's bad block on W's word and the
// block where W is wrong is fetched again; the part fails MD4 again. That failure blames
// nobody (the kept bytes have no sender), AICH is off for the download, the next attempt is the whole part with no kept
// byte, and the file ends right by MD4 alone. Downloaded again: the block, then the whole part. [aich-616] r3 when the
// maker fetched block 10 again itself, every byte of the part came from it: it is banned (rightly: the part hash says
// it sent a wrong byte), the part is recovered again from the proven hashes, block 10 comes from the honest source and
// the part fails again: another source than the first fetched block 10, so the root is in question: AICH off as above.
// Downloaded again then: block 10 twice and the whole part
void TstEngineAich::keptBlocksFailAgain()
{
    Env env(QStringLiteral("aich-keptfail"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6194);
    QByteArray sent = data;
    for (qint64 k = P + 4 * B; k < P + 4 * B + 50; ++k) sent[int(k)] = char(sent.at(int(k)) ^ 0x77);
    QByteArray wCopy = sent;
    for (qint64 k = P + 10 * B; k < P + 10 * B + 50; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x33);
    const AichTree w = aichOf(wCopy);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig m, g;
    m.data = sent;
    g.data = data;
    m.pref = g.pref = 1 << 20;
    m.bytesPerSec = g.bytesPerSec = 32 << 20;
    m.stallAfterBytes = true;
    m.stallAt = P;
    m.aichRoot = w.root;
    const qint64 sz = data.size();
    m.aichAnswer = [sz, w](qint64 part) { return entriesOf(sz, part, w); };
    // [aich-617] by construction (before: "good" queued for 4 s, and either of two paths): the maker alone holds part 1
    // and sends it once, "good" holds the rest, then (once the recovery of part 1 ran) block 10 too: block 10 comes again
    // from it (the maker's bytes are spent: its request times out), the part fails again, off for part 1; then "good"
    // holds everything and part 1 comes whole from it
    m.avail = {{P, 2 * P}};
    g.avail = {{0, P}, {2 * P, sz}};
    env.tuning.requestTimeoutMs = 3000;
    const SearchSource sm = ed->addSource(QStringLiteral("ed2k://maker"), m, QStringLiteral("maker"));
    const SearchSource sg = ed->addSource(QStringLiteral("ed2k://good"), g, QStringLiteral("good"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = w.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 43.bin"), data.size(), h, {sm, sg}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("aichRecoveries")).toInt() == 1, 60000);
    changeSource(ed, QStringLiteral("ed2k://good"), [](SourceConfig &c) { c.avail = {{0, P}, {P + 10 * B, P + 11 * B}, {2 * P, 3 * P + 4321}}; }, true);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("aichOffUnits")).toInt() == 1, 60000);
    changeSource(ed, QStringLiteral("ed2k://good"), [](SourceConfig &c) { c.avail.clear(); }, true);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == data.size(), 60000);
    const QVariantMap dbg = env.engine->debugInfo(id);
    const qint64 total = served(ed);
    report("kept blocks fail again (wrong root)", data.size(), total, dbg);
    const SrcInfo gi = srcInfo(dbg, QStringLiteral("good")), mi = srcInfo(dbg, QStringLiteral("maker"));
    const int rounds = 1;   // [aich-617] block 10 fetched again by the honest source: off at once (the one path now)
    qInfo("kept blocks fail again: maker banned %d, recoveries %d", int(mi.banned), dbg.value(QStringLiteral("aichRecoveries")).toInt());
    QVERIFY(!mi.banned);
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), rounds);
    QCOMPARE(dbg.value(QStringLiteral("aichKeptBytes")).toLongLong(), rounds * (P - B));
    // [aich-617] off for that part only (6.16: for the download)
    QCOMPARE(dbg.value(QStringLiteral("aichOffSwitched")).toInt(), 1);   // [aich-617] r2 switched off once,
    QCOMPARE(dbg.value(QStringLiteral("aichOffUnits")).toInt(), 0);      // and the mark went when the part verified
    QVERIFY(!dbg.value(QStringLiteral("aichOff")).toBool());
    QVERIFY(!gi.banned);
    QCOMPARE(gi.strikes, 0);
    QCOMPARE(asked(ed, QStringLiteral("ed2k://maker")), QList<qint64>{1});   // the second round uses the proven hashes
    QCOMPARE(total - data.size(), rounds * B + P);
    env.engineDown(true);
    QCOMPARE(readFile(dbg.value(QStringLiteral("partPath")).toString()).left(int(data.size())), data);
}

// [aich-616] r2 what the download learnt about AICH (the sources whose recovery data did not prove the root, "aichBad"
// in the saved state) holds for the root it was learnt under: stored under another root it is dropped, so the source
// is asked again; stored under this root it stays (nobody else said the root: given up at once, the whole part)
void TstEngineAich::staleAichState()
{
    for (const bool sameRoot : {false, true}) {
        OneSource o(QStringLiteral("aich-stale-%1").arg(int(sameRoot)), 3 * P + 4321, 6195);
        o.cfg.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};   // the last whole part (see oldBehaviourNote)
        o.cfg.queuedMs = 600000;   // nothing before the restart
        const QString id = o.start(true);
        QString key;
        QTRY_VERIFY_WITH_TIMEOUT(!(key = [&] {
            for (const QVariant &v : o.env.engine->debugInfo(id).value(QStringLiteral("sources")).toList())
                if (v.toMap().value(QStringLiteral("key")).toString().contains(QLatin1String("alice"))) return v.toMap().value(QStringLiteral("key")).toString();
            return QString();
        }()).isEmpty(), 10000);
        o.env.engineDown(true);
        QSqlQuery q = o.env.db->exec(QStringLiteral("SELECT engine_state FROM downloads WHERE id=?"), {id});
        QVERIFY(q.next());
        QVariantMap st = QCborValue::fromCbor(q.value(0).toByteArray()).toVariant().toMap();
        st.insert(QStringLiteral("aichBad"), QVariantList{key});
        // [aich-617] r2 and part 2 off: under another root forgotten (syncAichRoot), part 2 recovered; under this root kept
        st.insert(QStringLiteral("aichOffUnits"), QVariantList{2 * P});
        st.insert(QStringLiteral("aichRoot"), QString::fromLatin1((sameRoot ? o.tree.root : QByteArray(20, '\x11')).toHex()));
        bool ok = false;
        o.env.db->exec(QStringLiteral("UPDATE downloads SET engine_state=? WHERE id=?"), {QCborValue::fromVariant(st).toCbor(), id}, &ok);
        QVERIFY(ok);
        o.ed->configs[o.uri].queuedMs = 0;
        o.env.engineUp();
        QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
        QCOMPARE(readFile(o.env.info(id).savePath), o.data);
        const QVariantMap dbg = o.env.engine->debugInfo(id);
        const qint64 total = served(o.ed);
        report(sameRoot ? "aichBad stored under this root" : "aichBad stored under another root", o.data.size(), total, dbg);
        QCOMPARE(dbg.value(QStringLiteral("aichBadFrom")).toInt(), sameRoot ? 1 : 0);
        QCOMPARE(asked(o.ed, o.uri), sameRoot ? QList<qint64>{} : QList<qint64>{2});
        QCOMPARE(total - o.data.size(), sameRoot ? P : B);
        QCOMPARE(dbg.value(QStringLiteral("aichOffUnits")).toInt(), 0);   // [aich-617] r2 forgotten, or gone when the part verified
        o.env.engineDown(true);
    }
}

// [rev-aich-616] r2 reviewer: an isolated unit's owner stops sending, its request times out (it gives the unit up,
// r2 checkTimeouts), and its bytes then come late anyway (a slow link, the cancel not honoured). A third source may take
// the unit meanwhile. The file must end right, the late bytes must not be taken from a request that was cancelled, and
// nobody honest is banned. "first" sends part 1 wrong once (no AICH root: the whole part again)
void TstEngineAich::revR2OwnerTimesOutDeliversLate()
{
    Env env(QStringLiteral("rev2-aich-late"));
    tune(env);
    env.tuning.requestTimeoutMs = 2000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6194);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b, c;
    a.data = b.data = c.data = data;
    a.pref = b.pref = c.pref = 1 << 20;
    a.bytesPerSec = 32 << 20;
    b.bytesPerSec = c.bytesPerSec = 8 << 20;
    a.corrupt = {{P + 5 * B, P + 5 * B + 10}};
    a.corruptOnce = true;
    a.stallAfterBytes = true;   // it sends the file once, then nothing (its open request times out too)
    a.stallAt = data.size();
    // [aich-617] owner and third hold nothing until "first" sent the file (before: queued for 1.5 s)
    b.avail = c.avail = {{3 * P, 3 * P + 1}};
    c.maxPending = 1;
    b.pauseAt = 1 << 20;   // one MiB into what it sends (part 1, the isolated unit)
    b.pauseMs = 5000;      // its requests time out after 2 s; its bytes come 3 s after that
    b.ignoreCancel = true;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://first"), a, QStringLiteral("first"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://owner"), b, QStringLiteral("owner"));
    const SearchSource sc = ed->addSource(QStringLiteral("ed2k://third"), c, QStringLiteral("third"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 43.bin"), data.size(), hashesOf(data, 2), {sa, sb, sc}));
    QTRY_VERIFY_WITH_TIMEOUT(ed->served(QStringLiteral("ed2k://first")) >= data.size() - 1, 60000);
    for (const QString &u : {QStringLiteral("ed2k://owner"), QStringLiteral("ed2k://third")})
        changeSource(ed, u, [](SourceConfig &x) { x.avail.clear(); }, true);
    const bool done = env.waitDone(id, 60000);
    QTest::qWait(500);
    const QVariantMap dbg = env.engine->debugInfo(id);
    auto srv = [&](const QString &u) { qint64 n = 0; for (const auto &st : ed->stats) if (st->uri == u) n += st->served; return n; };
    const SrcInfo ai = srcInfo(dbg, QStringLiteral("first")), bi = srcInfo(dbg, QStringLiteral("owner")), ci = srcInfo(dbg, QStringLiteral("third"));
    qInfo("rev r2 late: done %d; served first %lld owner %lld third %lld; banned first %d owner %d third %d; strikes owner %d third %d; "
          "unit failures %d", int(done), srv(QStringLiteral("ed2k://first")), srv(QStringLiteral("ed2k://owner")), srv(QStringLiteral("ed2k://third")),
          int(ai.banned), int(bi.banned), int(ci.banned), bi.strikes, ci.strikes, dbg.value(QStringLiteral("unitFailures")).toInt());
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(!bi.banned);
    QVERIFY(!ci.banned);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);
}

// [rev-aich-616] r2 reviewer: the root is RIGHT. A poisoner sends block 7 of part 0 wrong every time it sends it, an
// honest source sends the rest; the recovery keeps 52 blocks and the poisoner gets the re-fetch of block 7 (the honest
// source starts late), so the part fails again after kept blocks. Is recovery then off for the download (an honest
// root switched off by one block), is the poisoner judged, and what does the next bad part cost?
void TstEngineAich::revR2PoisonerRepoisonsRefetch()
{
    Env env(QStringLiteral("rev2-aich-repoison"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6195);
    const AichTree t = aichOf(data);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig bad, good;
    bad.data = good.data = data;
    bad.pref = good.pref = 1 << 20;
    bad.bytesPerSec = 32 << 20;
    good.bytesPerSec = 32 << 20;
    bad.avail = {{0, P}};   // only part 0
    bad.corrupt = {{7 * B + 3, 7 * B + 4}};   // always
    good.corrupt = {{2 * P + 9 * B, 2 * P + 9 * B + 1}};   // an honest transfer error in part 2, once
    good.corruptOnce = true;
    good.avail = {{P, 3 * P + 4321}};   // not part 0 at first: the re-fetch of block 7 can only go to the poisoner
    // [aich-616] r3 then it has part 0 too (the file can end once the poisoner is banned): [aich-617] once it is banned
    // (before: after 8 s, which the poisoner's two failures had to beat)
    bad.aichRoot = good.aichRoot = t.root;
    const qint64 sz = data.size();
    bad.aichAnswer = good.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://poison"), bad, QStringLiteral("poison"));
    const SearchSource sg = ed->addSource(QStringLiteral("ed2k://honest"), good, QStringLiteral("honest"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = t.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 44.bin"), data.size(), h, {sb, sg}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 2, 30000);
    // the poisoner is the only source of part 0: it is banned once it sends the whole part wrong again (isolated)
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("poison")).banned, 30000);
    changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &c) { c.avail.clear(); }, true);
    // [aich-616] r3 the poisoner sent every byte of part 0 in both attempts: banned by the part hash alone, AICH stays on,
    // part 0 is recovered again and block 7 comes from the honest source once it has part 0
    const bool done = env.waitDone(id, 60000);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev r2 poisoner re-poisons the re-fetch (right root)", data.size(), served(ed), dbg);
    const SrcInfo pi = srcInfo(dbg, QStringLiteral("poison")), hi = srcInfo(dbg, QStringLiteral("honest"));
    qInfo("rev r2 repoison: done %d; poisoner banned %d strikes %d; honest banned %d strikes %d; aichOff %d", int(done), int(pi.banned),
          pi.strikes, int(hi.banned), hi.strikes, int(dbg.value(QStringLiteral("aichOff")).toBool()));
    // red on purpose (green since [aich-616] r3): one re-poisoned block switches recovery off for the whole download
    // although the root is right. From then on 6.15's rules hold: the honest source's one-byte transfer error in part 2 costs the whole part and
    // gets it banned by the black box ("had sent 9728000 bad bytes"), and the download gives up (2 sources banned)
    QVERIFY2(!dbg.value(QStringLiteral("aichOff")).toBool(), "one re-poisoned block switched AICH recovery off for the download (the root is right)");
    QVERIFY(!hi.banned);
    QVERIFY(pi.banned);   // [aich-616] r3
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(hi.strikes <= 1);   // its strike for part 2 stays (it did send that block wrong), no ban
    QCOMPARE(served(ed) - data.size(), 3 * B);   // block 7 twice, block 9 of part 2 once
}

// [aich-616] r3 the mixed case under a wrong root W (built from what "x" sends, and wrong in blocks 3 and 20 of part 1):
// x alone has blocks 0 to 9 of part 1 and sends block 4 wrong once (W proves that wrong block), y sends 3 MiB (from
// block 10 of part 1: block 20 among them) and then nothing, z comes later and has all but x's blocks. The recovery
// keeps block 4 and finds blocks 3 and 20 bad; x fetches block 3 again (it sent it the first time), z fetches block 20
// (y had sent it). The part fails again: a block came again from another source than the first: the root is in
// question, nobody is blamed, AICH off at this first failure after kept blocks (one recovery only: [aich-616] r4 with
// the first-sender check gone it would be recovered again), the whole part by MD4 alone, and the file ends right
void TstEngineAich::keptFailMixedSenders()
{
    Env env(QStringLiteral("aich-mixed"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6196);
    const qint64 sz = data.size();
    QByteArray wCopy = data;
    for (qint64 k = P + 4 * B + 7; k < P + 4 * B + 57; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x5a);   // as x sends it
    for (qint64 k = P + 3 * B; k < P + 3 * B + 50; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x33);
    for (qint64 k = P + 20 * B; k < P + 20 * B + 50; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x33);
    const AichTree w = aichOf(wCopy);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig x, y, z;
    x.data = y.data = z.data = data;
    x.pref = y.pref = z.pref = 1 << 20;
    x.bytesPerSec = y.bytesPerSec = z.bytesPerSec = 32 << 20;
    x.avail = {{P, P + 10 * B}};
    x.corrupt = {{P + 4 * B + 7, P + 4 * B + 57}};
    x.corruptOnce = true;
    // [aich-617] by construction (before: y had parts 0 and 1 and sent "3 MiB", z was queued for 2.5 s): y alone has
    // blocks 10 to 20 of part 1 and sends them once; z has the rest and, once the recovery ran, everything: block 20
    // again can only come from z
    y.avail = {{P + 10 * B, P + 21 * B}};
    y.stallAfterBytes = true;
    y.stallAt = 11 * B;
    z.avail = {{0, P}, {P + 21 * B, sz}};
    env.tuning.requestTimeoutMs = 3000;   // y's stalled requests go on to z
    x.aichRoot = y.aichRoot = z.aichRoot = w.root;
    x.aichAnswer = y.aichAnswer = z.aichAnswer = [sz, w](qint64 part) { return entriesOf(sz, part, w); };
    const SearchSource sx = ed->addSource(QStringLiteral("ed2k://x"), x, QStringLiteral("x"));
    const SearchSource sy = ed->addSource(QStringLiteral("ed2k://y"), y, QStringLiteral("y"));
    const SearchSource sz2 = ed->addSource(QStringLiteral("ed2k://z"), z, QStringLiteral("z"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = w.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 45.bin"), sz, h, {sx, sy, sz2}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("aichRecoveries")).toInt() == 1, 60000);
    changeSource(ed, QStringLiteral("ed2k://z"), [](SourceConfig &c) { c.avail = {{0, P}, {P + 10 * B, 3 * P + 4321}}; }, true);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == sz, 60000);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("kept blocks fail again, blocks from their first and from another sender (wrong root)", sz, served(ed), dbg);
    // [aich-617] off for that part only (6.16: for the download)
    QCOMPARE(dbg.value(QStringLiteral("aichOffSwitched")).toInt(), 1);   // [aich-617] r2 switched off once,
    QCOMPARE(dbg.value(QStringLiteral("aichOffUnits")).toInt(), 0);      // and the mark went when the part verified
    QVERIFY(!dbg.value(QStringLiteral("aichOff")).toBool());
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 1);   // off at the first failure after kept blocks
    // [aich-616] r4 no failure here had a single sender: nobody may be banned (OneSender with two senders would ban one)
    for (const QString &n : {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")})
        QVERIFY2(!srcInfo(dbg, n).banned, qPrintable(n + QStringLiteral(" was banned")));
    QCOMPARE(dbg.value(QStringLiteral("banned")).toInt(), 0);
    env.engineDown(true);
    QCOMPARE(readFile(dbg.value(QStringLiteral("partPath")).toString()).left(int(sz)), data);
}

// [aich-616] r3 a state saved with a kept mark ("aichKept") whose kept bytes the record does not hold (saved before they
// were synced, then killed): the mark is not taken. The part's failure is then judged as any first failure (a recovery
// that fetches one block again), not as a failure after kept blocks (AICH off, nobody blamed)
void TstEngineAich::staleKeptMark()
{
    OneSource o(QStringLiteral("aich-stalekept"), 3 * P + 4321, 6197);
    o.cfg.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};   // the last whole part (see oldBehaviourNote)
    o.cfg.queuedMs = 600000;   // nothing before the restart
    const QString id = o.start(true);
    QTest::qWait(500);
    o.env.engineDown(true);
    QSqlQuery q = o.env.db->exec(QStringLiteral("SELECT engine_state FROM downloads WHERE id=?"), {id});
    QVERIFY(q.next());
    QVariantMap st = QCborValue::fromCbor(q.value(0).toByteArray()).toVariant().toMap();
    st.insert(QStringLiteral("aichKept"),
              QVariantList{QVariantMap{{QStringLiteral("u"), 2 * P}, {QStringLiteral("r"), QVariantList{QVariantList{2 * P, 2 * P + 10 * B}}}}});
    bool ok = false;
    o.env.db->exec(QStringLiteral("UPDATE downloads SET engine_state=? WHERE id=?"), {QCborValue::fromVariant(st).toCbor(), id}, &ok);
    QVERIFY(ok);
    o.ed->configs[o.uri].queuedMs = 0;
    o.env.engineUp();
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    const qint64 total = served(o.ed);
    report("a kept mark the record does not hold", o.data.size(), total, dbg);
    QVERIFY(!dbg.value(QStringLiteral("aichOff")).toBool());
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 1);
    QCOMPARE(total - o.data.size(), B);
    o.env.engineDown(true);
}

// [rev-aich-616] r3 reviewer: a link's wrong root W (built from what "maker" sends: block 4 of part 1 bad; W is also
// wrong in block 10) and an honest Gnutella copy found by name ("gnut", a candidate: not trusted until a unit of it
// verifies). maker is the only sender of part 1: its failure after kept blocks (maker fetched block 10 again itself) is
// OneSender and maker is banned, rightly. The part is recovered again from W's proven hashes (maker's bad block 4 is
// kept again) and block 10 is fetched by the candidate, its first bytes in the download. The part fails MD4 again
// because of the kept block, and onUnitFailed takes the untrusted branch BEFORE the AICH one: the candidate, which sent
// only right bytes, is banned ("Did not match") and, being the last of its network, the Gnutella copy is dropped.
// An honest eD2k source "late" lets the file end
void TstEngineAich::revR3CandidateBannedThroughWrongRoot()
{
    Env env(QStringLiteral("rev3-aich-cand"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * P + 4321, 6290);
    QByteArray sent = data;
    for (qint64 k = P + 4 * B; k < P + 4 * B + 50; ++k) sent[int(k)] = char(sent.at(int(k)) ^ 0x77);
    QByteArray wCopy = sent;
    for (qint64 k = P + 10 * B; k < P + 10 * B + 50; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x33);
    const AichTree w = aichOf(wCopy);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig m, c, l;
    m.data = sent;
    c.data = l.data = data;
    m.pref = c.pref = l.pref = 1 << 20;
    m.bytesPerSec = c.bytesPerSec = l.bytesPerSec = 32 << 20;
    m.aichRoot = w.root;
    const qint64 sz = data.size();
    m.aichAnswer = [sz, w](qint64 part) { return entriesOf(sz, part, w); };
    // [aich-617] the candidate sends nothing until maker's two attempts at part 1 are over (maker banned), "late" nothing
    // until the candidate's attempt is (off for part 1); before: queued for 2.5 s and 9 s
    c.stallAfterBytes = l.stallAfterBytes = true;
    c.stallAt = l.stallAt = 0;
    const SearchSource sm = ed->addSource(QStringLiteral("ed2k://maker"), m, QStringLiteral("maker"));
    SearchSource sc = gn->addSource(QStringLiteral("gnut://9.0.0.1/ep46.bin"), c, QStringLiteral("gnut"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), hashesOf(data, 1).toVariant());   // its SHA-1 (right; the download has none)
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://late"), l, QStringLiteral("late"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = w.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 46.bin"), sz, h, {sm, sc, sl}));
    QElapsedTimer t;
    t.start();
    bool candBanned = false, candLet = false, lateLet = false;
    while (t.elapsed() < 90000) {
        QTest::qWait(100);
        const QVariantMap d = env.engine->debugInfo(id);
        if (srcInfo(d, QStringLiteral("gnut")).banned) candBanned = true;
        if (!candLet && srcInfo(d, QStringLiteral("maker")).banned) {
            candLet = true;
            changeSource(gn, QStringLiteral("gnut://9.0.0.1/ep46.bin"), [](SourceConfig &x) { x.stallAfterBytes = false; }, true);
        }
        if (candLet && !lateLet && (d.value(QStringLiteral("aichOffUnits")).toInt() > 0 || candBanned)) {
            lateLet = true;
            changeSource(ed, QStringLiteral("ed2k://late"), [](SourceConfig &x) { x.stallAfterBytes = false; }, true);
        }
        if (d.value(QStringLiteral("verified")).toLongLong() == sz) break;
    }
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev r3 candidate after a wrong root's kept block", sz, served(ed) + served(gn), dbg);
    qInfo("rev r3 cand: maker banned %d; candidate banned %d (seen %d); late banned %d; verified %lld of %lld; gnut served %lld; candNets %s",
          int(srcInfo(dbg, QStringLiteral("maker")).banned), int(srcInfo(dbg, QStringLiteral("gnut")).banned), int(candBanned),
          int(srcInfo(dbg, QStringLiteral("late")).banned), dbg.value(QStringLiteral("verified")).toLongLong(), sz, served(gn),
          qPrintable(QString::fromUtf8(QCborValue::fromVariant(dbg.value(QStringLiteral("candNets"))).toDiagnosticNotation().toUtf8())));
    QVERIFY2(served(gn) > 0, "the candidate was not used: the row did not reach its case");
    QVERIFY2(!candBanned, "an honest candidate that sent only right bytes was banned for a block the wrong root made us keep");
    QVERIFY(!srcInfo(dbg, QStringLiteral("late")).banned);
}

// [rev-aich-616] r3 reviewer: one liar, and (withRoot) a RIGHT root. "liar" sends block 7 of part 0 wrong every time and
// has parts 0 and 1; "honest" sends only right bytes and has the second half of part 0 and part 1 (as a partial
// Gnutella source would, or any source whose map covers part of a unit), everything once the liar is banned ([aich-617];
// before: after 8 s). The first attempt at
// part 0 is written by both: a strike each. With the root: the re-fetch of block 7 is liar's (the only source with the
// whole unit): Again; the recovery avoids liar but nobody else can fetch the block, so liar fetches it again (the
// fallback) and the part fails a third time: Off, AICH is switched off for the download by one liar under a right
// root ([aich-617] now for part 0 only: the 6.16 limit M1 is lifted, the row asserts it). Then (with or without the root) the unit is isolated and is to come "whole, from one source", but r3 item 2
// lets only a source with the whole unit own it and does not keep "honest" away: both write part 0 again, each
// failure strikes both, and at the third strike the honest source is banned with the liar ("giving up: 2 sources
// banned"). Before r3 whoever asked first owned the unit: the partial source (a stall, the reason for item 2) or the
// liar, alone, banned by the isolation rule at its next failure; the honest one was not struck a second time
void TstEngineAich::revR3PartialHolderStruck(bool withRoot)
{
    Env env(QStringLiteral("rev3-aich-partial-%1").arg(int(withRoot)));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6291);
    const qint64 sz = data.size();
    const AichTree t = aichOf(data);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig liar, honest;
    liar.data = honest.data = data;
    liar.pref = honest.pref = 1 << 20;
    liar.bytesPerSec = 8 << 20;
    honest.bytesPerSec = 32 << 20;
    liar.avail = {{0, 2 * P}};
    liar.corrupt = {{7 * B + 3, 7 * B + 4}};   // always
    honest.avail = {{P / 2, 2 * P}};   // [aich-617] everything once the liar is banned (before: after 8 s)
    if (withRoot) {
        liar.aichRoot = honest.aichRoot = t.root;
        liar.aichAnswer = honest.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    }
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://liar"), liar, QStringLiteral("liar"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), honest, QStringLiteral("honest"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    if (withRoot) h.aich = t.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 47.bin"), sz, h, {sl, sh}));
    QElapsedTimer clock;
    clock.start();
    bool honestBanned = false, granted = false;
    qint64 offAtMs = -1;
    while (clock.elapsed() < 90000) {
        QTest::qWait(100);
        const QVariantMap d = env.engine->debugInfo(id);
        if (srcInfo(d, QStringLiteral("honest")).banned) honestBanned = true;
        if (offAtMs < 0 && d.value(QStringLiteral("aichOff")).toBool()) offAtMs = clock.elapsed();
        if (!granted && (srcInfo(d, QStringLiteral("liar")).banned || honestBanned)) {
            granted = true;
            changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &c) { c.avail.clear(); }, true);
        }
        if (env.info(id).state == TransferState::Completed) break;
    }
    QTest::qWait(300);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report(withRoot ? "rev r3 partial holder (right root)" : "rev r3 partial holder (no root)", sz, served(ed), dbg);
    qInfo("rev r3 partial %d: AICH off %d (at %lld ms); liar banned %d strikes %d; honest banned %d (seen %d) strikes %d; done %d; status %s",
          int(withRoot), int(dbg.value(QStringLiteral("aichOff")).toBool()), offAtMs, int(srcInfo(dbg, QStringLiteral("liar")).banned),
          srcInfo(dbg, QStringLiteral("liar")).strikes, int(srcInfo(dbg, QStringLiteral("honest")).banned), int(honestBanned),
          srcInfo(dbg, QStringLiteral("honest")).strikes, int(env.info(id).state == TransferState::Completed), qPrintable(env.info(id).statusText));
    // [aich-616] r4 known limit of 6.16 (M1): one liar that is the only ready source with the whole unit goes Again, then
    // fetches the block itself again (the fallback) and switches AICH off for the download. [aich-617] now off for its
    // part only (it may still be, the liar alone holds the whole part): the other parts keep recovery
    if (withRoot) QVERIFY2(!dbg.value(QStringLiteral("aichOff")).toBool(), "one liar switched AICH recovery off for the download under a right root");
    QVERIFY(dbg.value(QStringLiteral("aichOffSwitched")).toInt() <= 1);
    QVERIFY2(!honestBanned, "an honest source that sent only right bytes was banned: the isolated re-fetch was shared with the liar");
    // [rev-aich-616] r4 reviewer: H1(a) keeps the honest partial source out of the isolated unit while the liar (whole
    // unit) is ready, so it is never in a failed re-fetch: no strike at all. Without H1(a) it gets one (and only H1(b)
    // and the strike on proof keep it from a ban): this line is the only one that kills a mutant with H1(a) removed
    QCOMPARE(srcInfo(dbg, QStringLiteral("honest")).strikes, 0);
    QVERIFY2(env.info(id).state == TransferState::Completed, qPrintable(env.info(id).statusText));
}
void TstEngineAich::revR3LiarAloneHolderSwitchesOff() { revR3PartialHolderStruck(true); }
void TstEngineAich::revR3PartialHolderNoAich() { revR3PartialHolderStruck(false); }

// [rev-aich-616] r3 reviewer: a short fuzz through the fakes. Each run: a 4-unit file, 2 to 4 sources of which 1 or 2
// are liars (1 to 3 single-byte bad blocks in random places, always or once, sometimes stalling), the others send only
// right bytes (honest) and have everything after a while; the trusted root right, or (1 in 3) W built from the first
// liar's copy and wrong in 1 or 2 more blocks. Asserted: no honest source is ever banned, a finished file / a fully
// verified part file holds the right bytes, and each run ends (every unit verified) within 60 s.
// MX_REV3_FUZZ_RUNS (default 2; the reviewer ran 12 and more), MX_REV3_FUZZ_SEED (default 1)
void TstEngineAich::revR3Fuzz()
{
    const int runs = qMax(1, qEnvironmentVariableIsSet("MX_REV3_FUZZ_RUNS") ? qEnvironmentVariableIntValue("MX_REV3_FUZZ_RUNS") : 2);   // [aich-616] r4 short by default
    const int seed0 = qEnvironmentVariableIsSet("MX_REV3_FUZZ_SEED") ? qEnvironmentVariableIntValue("MX_REV3_FUZZ_SEED") : 1;
    const bool hard = qEnvironmentVariableIntValue("MX_REV3_FUZZ_HARD") == 1;
    // [rev-aich-617] reviewer: MX_REV3_FUZZ_MIX=1 also draws (from its own generator, the runs above stay as they were)
    // a file with no root (1 in 3 of the right-root runs), a stop in the middle (clean or a kill, 1 in 2) and a liar
    // that sends in small pieces (16 KiB requests, each finished after half of it: 1 in 3)
    const bool mix = qEnvironmentVariableIntValue("MX_REV3_FUZZ_MIX") == 1;
    int honestBans = 0, wrongBytes = 0, notEnded = 0, offs = 0;
    QStringList fails;
    for (int run = 0; run < runs; ++run) {
        const int seed = seed0 + run;
        QRandomGenerator rng(quint32(seed) * 7919u + 13u);
        QRandomGenerator rng2(quint32(seed) * 104729u + 7u);   // [rev-aich-617]
        const bool noRoot = mix && rng2.bounded(3) == 0;
        const int stopAtMs = mix && rng2.bounded(2) == 0 ? 500 + int(rng2.bounded(4000)) : -1;
        const bool killStop = rng2.bounded(2) == 0;
        const bool tiny = mix && rng2.bounded(3) == 0;
        Env env(QStringLiteral("rev3-fuzz-%1").arg(seed));
        tune(env);
        env.tuning.requestTimeoutMs = 3000;
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        const qint64 sz = 3 * P + 4321;
        const QByteArray data = randomBytes(sz, quint32(7000 + seed));
        const AichTree right = aichOf(data);
        ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
        const int nSrc = 2 + int(rng.bounded(3));
        const int nLiars = 1 + int(rng.bounded(qMin(2, nSrc - 1)));
        const bool wrongRoot = rng.bounded(3) == 0 && !noRoot;   // [rev-aich-617] (a no-root run has no wrong root)
        auto randBlock = [&](int part) {
            const qint64 s = qint64(part) * P;
            const qint64 e = qMin(s + P, sz);
            const qint64 nb = (e - s + B - 1) / B;
            return s + qint64(rng.bounded(quint32(nb))) * B;
        };
        QList<SourceConfig> cfgs;
        for (int i = 0; i < nSrc; ++i) {
            SourceConfig c;
            c.data = data;
            c.pref = 1 << 20;
            c.bytesPerSec = int((8 + rng.bounded(25)) << 20);
            c.queuedMs = int(rng.bounded(3)) * 1000;
            if (hard) {   // MX_REV3_FUZZ_HARD=1: liars fast and first, a bad block in every part they send
                c.bytesPerSec = i < nLiars ? int((24 + rng.bounded(9)) << 20) : int((8 + rng.bounded(17)) << 20);
                c.queuedMs = i < nLiars ? 0 : int(rng.bounded(1500));
            }
            if (i < nLiars && hard)
                for (int part = 0; part < 3; ++part) {
                    const qint64 b = randBlock(part);
                    c.corrupt << qMakePair(b + 11, b + 12);
                }
            if (i < nLiars) {
                const int n = 1 + int(rng.bounded(3));
                for (int k = 0; k < n; ++k) {
                    const qint64 b = randBlock(int(rng.bounded(4)));
                    const qint64 at = b + qint64(rng.bounded(quint32(qMin(B, sz - b))));
                    c.corrupt << qMakePair(at, at + 1);
                }
                c.corruptOnce = rng.bounded(3) == 0;
                if (tiny && i == 0) {   // [rev-aich-617]
                    c.pref = 16 * 1024;
                    c.shortRequests = true;
                }
                if (rng.bounded(4) == 0) {
                    c.stallAfterBytes = true;
                    c.stallAt = sz / 2 + qint64(rng.bounded(quint32(sz)));
                }
                if (rng.bounded(2) == 0) {   // a part of the file only
                    const int p0 = int(rng.bounded(3));
                    c.avail = {{qint64(p0) * P, qMin(sz, qint64(p0 + 2) * P)}};
                }
            } else {
                if (rng.bounded(2) == 0) {
                    const int p0 = int(rng.bounded(3));
                    c.avail = {{qint64(p0) * P, qMin(sz, qint64(p0 + 1) * P + P / 2)}};
                    c.availAllAfterMs = 3000 + int(rng.bounded(6000));
                }
            }
            cfgs << c;
        }
        QByteArray wCopy = data;
        for (const auto &r : std::as_const(cfgs[0].corrupt))
            for (qint64 k = r.first; k < r.second; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x5a);
        const int extra = 1 + int(rng.bounded(2));
        for (int k = 0; k < extra; ++k) {
            const qint64 b = randBlock(int(rng.bounded(4)));
            wCopy[int(b)] = char(wCopy.at(int(b)) ^ 0x33);
        }
        const AichTree w = aichOf(wCopy);
        const AichTree &tr = wrongRoot ? w : right;
        QList<SearchSource> srcs;
        QStringList names;
        for (int i = 0; i < nSrc; ++i) {
            SourceConfig &c = cfgs[i];
            // under the wrong root the liars say it (the link's maker); honest sources say the real root
            const AichTree &said = (wrongRoot && i >= nLiars) ? right : tr;
            c.aichRoot = said.root;
            c.aichAnswer = [said](qint64 part) { return entriesOf(sz, part, said); };
            const QString n = (i < nLiars ? QStringLiteral("liar%1") : QStringLiteral("honest%1")).arg(i);
            names << n;
            srcs << ed->addSource(QStringLiteral("ed2k://") + n, c, n);
        }
        env.engineUp();
        FileHashes h = hashesOf(data, 2);
        if (!noRoot) h.aich = tr.root;
        const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode %1.bin").arg(100 + seed), sz, h, srcs));
        QElapsedTimer clock;
        clock.start();
        QSet<QString> bannedHonest;
        bool ended = false, stopped = false;
        while (clock.elapsed() < 60000 + (stopAtMs >= 0 ? 30000 : 0)) {
            QTest::qWait(100);
            if (!stopped && stopAtMs >= 0 && clock.elapsed() >= stopAtMs) {   // [rev-aich-617]
                stopped = true;
                env.engineDown(!killStop);
                env.engineUp();
                continue;
            }
            const QVariantMap d = env.engine->debugInfo(id);
            for (int i = nLiars; i < nSrc; ++i)
                if (srcInfo(d, names[i]).banned) bannedHonest.insert(names[i]);
            if (d.value(QStringLiteral("verified")).toLongLong() == sz) { ended = true; break; }
        }
        QTest::qWait(500);   // a black box verdict after the last verification
        QVariantMap dbg = env.engine->debugInfo(id);
        if (!wrongRoot)   // (under a wrong root the whole-file check against it follows: 6.15's rules, not AICH's)
            for (int i = nLiars; i < nSrc; ++i)
                if (srcInfo(dbg, names[i]).banned) bannedHonest.insert(names[i]);
        const bool off = dbg.value(QStringLiteral("aichOff")).toBool() || dbg.value(QStringLiteral("aichOffSwitched")).toInt() > 0;   // [aich-617]
        offs += off ? 1 : 0;
        bool bytesOk = true;
        if (ended) {
            if (!wrongRoot) env.waitDone(id, 10000);
            const QString path = env.info(id).state == TransferState::Completed ? env.info(id).savePath : dbg.value(QStringLiteral("partPath")).toString();
            env.engineDown(true);
            bytesOk = readFile(path).left(int(sz)) == data;
        } else {
            env.engineDown(true);
        }
        QStringList liarText;
        for (int i = 0; i < nLiars; ++i) {
            QStringList r;
            for (const auto &x : std::as_const(cfgs[i].corrupt)) r << QString::number(x.first / P) + QLatin1Char(':') + QString::number((x.first % P) / B);
            liarText << QStringLiteral("%1[%2%3%4%5]").arg(names[i], r.join(QLatin1Char(',')), cfgs[i].corruptOnce ? QStringLiteral(" once") : QString(),
                                                         cfgs[i].stallAfterBytes ? QStringLiteral(" stall") : QString(),
                                                         cfgs[i].avail.isEmpty() ? QString() : QStringLiteral(" partial"));
        }
        const QString line = QStringLiteral("fuzz seed %1: %2 sources, %3 root, liars %4; ended %5 in %6 ms, AICH off %7, unit failures %8, "
                                            "recoveries %9, honest banned {%10}, bytes ok %11")
                                 .arg(seed).arg(nSrc).arg(QString(noRoot ? QStringLiteral("NO") : wrongRoot ? QStringLiteral("WRONG") : QStringLiteral("right"))
                                                              + (stopAtMs >= 0 ? QStringLiteral(" (%1 at %2 ms)").arg(killStop ? QStringLiteral("killed") : QStringLiteral("stopped")).arg(stopAtMs) : QString())
                                                              + (tiny ? QStringLiteral(" tiny") : QString()),
                                                          liarText.join(QLatin1Char(' ')))
                                 .arg(int(ended)).arg(clock.elapsed()).arg(int(off)).arg(dbg.value(QStringLiteral("unitFailures")).toInt())
                                 .arg(dbg.value(QStringLiteral("aichRecoveries")).toInt()).arg(QStringList(bannedHonest.values()).join(QLatin1Char(',')))
                                 .arg(int(bytesOk));
        qInfo("%s", qPrintable(line));
        if (!bannedHonest.isEmpty()) { ++honestBans; fails << line; }
        if (!bytesOk) { ++wrongBytes; fails << line; }
        if (!ended) { ++notEnded; fails << line; }
    }
    qInfo("fuzz: %d runs, honest banned in %d, wrong bytes in %d, not ended in %d, AICH off in %d", runs, honestBans, wrongBytes, notEnded, offs);
    QVERIFY2(wrongBytes == 0, qPrintable(fails.join(QLatin1Char('\n'))));
    QVERIFY2(honestBans == 0, qPrintable(fails.join(QLatin1Char('\n'))));
    QVERIFY2(notEnded == 0, qPrintable(fails.join(QLatin1Char('\n'))));
}

namespace {
// [aich-616] macfix the strike race by construction, not by speed: the poisoner alone holds block 7 of every part (and
// sends it wrong, then nothing more), the honest source first holds block 0 only. The test lets the honest source hold
// more (as a partial source's map grows) only once it has seen what it waits for: first every block 7 sent, then (all
// but block 7) every part failed, then (everything) the parts can verify. No part can verify before the last step,
// whatever source the scheduler picks and however slow the machine
struct StrikeRace {
    static constexpr qint64 parts = 6;
    QByteArray data;
    QString poison = QStringLiteral("ed2k://poison"), honest = QStringLiteral("ed2k://honest");
    QList<QPair<qint64, qint64>> sevens, others;
    StrikeRace() : data(randomBytes(parts * P - 1000, 6198))
    {
        qint64 at = 0;
        for (qint64 p = 0; p < parts; ++p) {
            sevens << qMakePair(p * P + 7 * B, p * P + 8 * B);
            others << qMakePair(at, p * P + 7 * B);
            at = p * P + 8 * B;
        }
        others << qMakePair(at, qint64(data.size()));
    }
    QList<SearchSource> add(TestPlugin *ed, const QByteArray &root, const AichTree &t) const
    {
        SourceConfig bad, good;
        bad.data = good.data = data;
        bad.pref = good.pref = 1 << 20;
        bad.bytesPerSec = good.bytesPerSec = 32 << 20;
        bad.avail = sevens;
        for (qint64 p = 0; p < parts; ++p) bad.corrupt << qMakePair(p * P + 7 * B + 3, p * P + 7 * B + 4);
        bad.stallAfterBytes = true;   // its blocks once, then nothing: a block 7 again never comes from it
        bad.stallAt = parts * B;
        good.avail = {{0, B}};
        if (!root.isEmpty()) {
            bad.aichRoot = good.aichRoot = root;
            const qint64 sz = data.size();
            bad.aichAnswer = good.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
        }
        return {ed->addSource(poison, bad, QStringLiteral("poison")), ed->addSource(honest, good, QStringLiteral("honest"))};
    }
    // the honest source holds `avail` from now on (empty: everything)
    void grant(TestPlugin *ed, const QList<QPair<qint64, qint64>> &avail) const
    {
        changeSource(ed, honest, [&avail](SourceConfig &c) { c.avail = avail; }, true);
    }
};
} // namespace

// [aich-616] r3b the strike race, forced: a poisoner sends one bad block in every part, an honest source the rest, and
// every part fails before any can verify. On d7e6bae the honest source had a strike for every failed part the black
// box would forgive, and was banned at its third.
// [aich-616] r4 now a failure the black box records strikes nobody; the box strikes or bans who sent a wrong byte once
// the part verifies: the honest source is never struck, the poisoner is banned and the file ends right.
// [aich-616] macfix all six parts fail before any verifies by construction (StrikeRace), not by late answers
void TstEngineAich::strikeRaceHonestNotBanned()
{
    Env env(QStringLiteral("aich-race"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;   // a block 7 asked of the poisoner (which sends nothing more) goes to the honest source
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const StrikeRace r;
    const AichTree t = aichOf(r.data);
    const qint64 sz = r.data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(r.data));
    const QList<SearchSource> srcs = r.add(ed, t.root, t);
    env.engineUp();
    FileHashes h = hashesOf(r.data, 2);
    h.aich = t.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 46.bin"), sz, h, srcs));
    QTRY_VERIFY_WITH_TIMEOUT(ed->served(r.poison) >= StrikeRace::parts * B, 60000);   // every block 7, wrong
    r.grant(ed, r.others);
    int honestMost = 0;   // the most strikes the honest source had at once
    QElapsedTimer clock;
    clock.start();
    auto watch = [&] {
        const QVariantMap d = env.engine->debugInfo(id);
        honestMost = qMax(honestMost, srcInfo(d, QStringLiteral("honest")).strikes);
        return d;
    };
    while (clock.elapsed() < 120000) {   // every part fails (none can verify yet); or the honest source is struck
        const QVariantMap d = watch();
        if (d.value(QStringLiteral("unitFailures")).toInt() >= StrikeRace::parts || honestMost > 0) break;
        QTest::qWait(20);
    }
    const int failedFirst = env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt();
    r.grant(ed, {});   // now the parts can verify, with block 7 from the honest source
    while (env.engine->transfer(id).state != TransferState::Completed && clock.elapsed() < 180000) {
        const QVariantMap d = watch();
        if (srcInfo(d, QStringLiteral("honest")).banned) break;
        QTest::qWait(50);
    }
    const bool done = env.waitDone(id, 1000);
    const QVariantMap dbg = watch();
    report("strike race (every part fails before any verifies)", sz, served(ed), dbg);
    const SrcInfo pi = srcInfo(dbg, QStringLiteral("poison")), hi = srcInfo(dbg, QStringLiteral("honest"));
    qInfo("race: done %d; failed before any verified %d; poisoner banned %d strikes %d; honest banned %d strikes %d (at most %d); "
          "unit failures %d", int(done), failedFirst, int(pi.banned), pi.strikes, int(hi.banned), hi.strikes, honestMost,
          dbg.value(QStringLiteral("unitFailures")).toInt());
    QCOMPARE(honestMost, 0);   // [aich-616] r4 (on d7e6bae: struck at every failure, banned at the third)
    QCOMPARE(failedFirst, int(StrikeRace::parts));   // the race happened: every part failed before any verified
    QVERIFY2(!hi.banned, "the honest source was banned on strikes the black box would have forgiven");
    QVERIFY(pi.banned);
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), int(StrikeRace::parts));   // each part failed once: its block 7 again came right
    QCOMPARE(readFile(env.info(id).savePath), r.data);
}

// [aich-616] r4 the same setup without a trusted root (the strike on proof is kept to parts AICH works on): nothing
// changes from 6.15, a strike at each failure for every sender of the part.
// [aich-617] the meaning changed: every eD2k part has a black box block by block now, with or without a root, so the
// failures strike nobody here either; once the parts can verify (StrikeRace: not before the test lets them) the black
// box proves the poisoner's blocks wrong (all it sent: banned by the 32 % rule) and the honest source's right. 6.16
// struck both at each failure and banned both at the third
void TstEngineAich::strikeRaceWithoutRoot()
{
    Env env(QStringLiteral("aich-race-noroot"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;   // a block 7 asked of the poisoner (which sends nothing more) goes to the honest source
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const StrikeRace r;
    ed->hashSetOnFind << qMakePair(P, ed2kParts(r.data));
    const QList<SearchSource> srcs = r.add(ed, QByteArray(), AichTree());
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 49.bin"), r.data.size(), hashesOf(r.data, 2), srcs));
    QTRY_VERIFY_WITH_TIMEOUT(ed->served(r.poison) >= StrikeRace::parts * B, 60000);
    r.grant(ed, r.others);
    QElapsedTimer clock;
    clock.start();
    int strikesMost = 0;   // the most strikes either source had before any part could verify
    while (clock.elapsed() < 120000) {
        const QVariantMap d = env.engine->debugInfo(id);
        strikesMost = qMax(strikesMost, qMax(srcInfo(d, QStringLiteral("poison")).strikes, srcInfo(d, QStringLiteral("honest")).strikes));
        if (d.value(QStringLiteral("unitFailures")).toInt() >= StrikeRace::parts || strikesMost > 0) break;
        QTest::qWait(20);
    }
    const int failedFirst = env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt();
    r.grant(ed, {});
    const bool done = env.waitDone(id, 120000);
    QTest::qWait(300);   // the black box's verdict on the last part
    const QVariantMap dbg = env.engine->debugInfo(id);
    const SrcInfo pi = srcInfo(dbg, QStringLiteral("poison")), hi = srcInfo(dbg, QStringLiteral("honest"));
    qInfo("without a root: failed before any verified %d, strikes then at most %d; poisoner banned %d strikes %d; honest banned %d strikes %d; done %d",
          failedFirst, strikesMost, int(pi.banned), pi.strikes, int(hi.banned), hi.strikes, int(done));
    QCOMPARE(failedFirst, int(StrikeRace::parts));
    QCOMPARE(strikesMost, 0);   // no strike at a failure (6.16: one per failure for each sender)
    QVERIFY(pi.banned);         // on proof, once the parts verified
    QVERIFY(!hi.banned);
    QCOMPARE(hi.strikes, 0);
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), r.data);
}

// [aich-616] r4 the case the "OneSender" rule must not reach with two senders: a wrong root W built from what "y" sends
// (y alone has blocks 0 to 9 of part 1 and sends block 4 wrong once; W proves that block) and wrong in block 10, which
// only the honest "h" has (h has everything but y's blocks). The recovery keeps y's block 4 and finds block 10 bad; h
// fetches it again (its first sender), the part fails again: every bad block came again from its first sender, the
// kept bytes came from two: Again, nobody blamed; then off, the whole part by MD4 alone. h may never be banned, y only
// on the proof of the black box (never by the isolation rule a single sender gets)
void TstEngineAich::againTwoSendersNobodyBanned()
{
    Env env(QStringLiteral("aich-again2"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6201);
    const qint64 sz = data.size();
    QByteArray wCopy = data;
    for (qint64 k = P + 4 * B + 7; k < P + 4 * B + 57; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x5a);   // as y sends it
    for (qint64 k = P + 10 * B; k < P + 10 * B + 50; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x33);
    const AichTree w = aichOf(wCopy);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig y, hc;
    y.data = hc.data = data;
    y.pref = hc.pref = 1 << 20;
    y.bytesPerSec = hc.bytesPerSec = 32 << 20;
    y.avail = {{P, P + 10 * B}};
    y.corrupt = {{P + 4 * B + 7, P + 4 * B + 57}};
    y.corruptOnce = true;
    hc.avail = {{0, P}, {P + 10 * B, sz}};
    y.aichRoot = w.root;
    y.aichAnswer = [sz, w](qint64 part) { return entriesOf(sz, part, w); };
    const SearchSource sy = ed->addSource(QStringLiteral("ed2k://y"), y, QStringLiteral("y"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://h"), hc, QStringLiteral("h"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = w.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 50.bin"), sz, h, {sy, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == sz
                                 || srcInfo(env.engine->debugInfo(id), QStringLiteral("|h")).banned,
                             60000);
    QVERIFY2(!srcInfo(env.engine->debugInfo(id), QStringLiteral("|h")).banned, "h, honest, was banned");
    QTest::qWait(300);   // the black box's verdict
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("kept blocks fail again, two senders, each bad block from its first sender (wrong root)", sz, served(ed), dbg);
    QString yWhy;
    for (const QVariant &v : dbg.value(QStringLiteral("sources")).toList())
        if (v.toMap().value(QStringLiteral("key")).toString().contains(QStringLiteral("|y"))) yWhy = v.toMap().value(QStringLiteral("why")).toString();
    qInfo("again2: y banned %d (%s) strikes %d; h banned %d strikes %d; recoveries %d", int(srcInfo(dbg, QStringLiteral("|y")).banned),
          qPrintable(yWhy), srcInfo(dbg, QStringLiteral("|y")).strikes, int(srcInfo(dbg, QStringLiteral("|h")).banned),
          srcInfo(dbg, QStringLiteral("|h")).strikes, dbg.value(QStringLiteral("aichRecoveries")).toInt());
    // [aich-617] off for that part only (6.16: for the download)
    QCOMPARE(dbg.value(QStringLiteral("aichOffSwitched")).toInt(), 1);   // [aich-617] r2 switched off once,
    QCOMPARE(dbg.value(QStringLiteral("aichOffUnits")).toInt(), 0);      // and the mark went when the part verified
    QVERIFY(!dbg.value(QStringLiteral("aichOff")).toBool());
    // [aich-617] L-2: Again once, then off: exactly two recoveries (without the bound on Again the part is recovered
    // again and again, h fetching block 10 right each time under the wrong root, and never ends)
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 2);
    QVERIFY2(!srcInfo(dbg, QStringLiteral("|h")).banned, "h, honest, was banned");
    QCOMPARE(srcInfo(dbg, QStringLiteral("|h")).strikes, 0);
    QVERIFY2(!yWhy.contains(QStringLiteral("isolated")), qPrintable(QStringLiteral("y was banned as a single sender: ") + yWhy));
    env.engineDown(true);
    QCOMPARE(readFile(dbg.value(QStringLiteral("partPath")).toString()).left(int(sz)), data);
}

// [rev-aich-616] r4 reviewer: M1's consequence, with the strike on proof. The setup of revR3PartialHolderStruck(true)
// (a right root; "liar" sends block 7 of part 0 wrong every time and is the only ready source with the whole of part 0;
// "honest" has the second half of part 0 and part 1, everything once AICH is off for part 0 ([aich-617]; before:
// after 8 s), and the honest source makes ONE transfer error, in part 2, which only it has and fetches after that,
// i.e. after the liar switched AICH off (6.16: for the download; Again, fallback, Off at about 1 s). The failure of
// part 2 strikes nobody (proofOnly). In 6.16, with AICH off, no recovery cut its black box at the blocks and at the
// verify the coarse entry ("any bad byte") banned the honest source for its one bad byte (6.16 known limit, an XFAIL).
// [aich-617] AICH is off for part 0 only, so part 2 is recovered (one block again), and the black box is per block at
// every eD2k failure anyway: one bad block, under 32 %, one strike, no ban
void TstEngineAich::revR4OffThenOneTransferError()
{
    Env env(QStringLiteral("rev4-aich-off-error"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6291);
    const qint64 sz = data.size();
    const AichTree t = aichOf(data);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig liar, honest;
    liar.data = honest.data = data;
    liar.pref = honest.pref = 1 << 20;
    liar.bytesPerSec = 8 << 20;
    honest.bytesPerSec = 32 << 20;
    liar.avail = {{0, 2 * P}};
    liar.corrupt = {{7 * B + 3, 7 * B + 4}};   // always
    honest.avail = {{P / 2, 2 * P}};   // [aich-617] everything once AICH is off for part 0 (before: after 8 s)
    honest.corrupt = {{2 * P + 9 * B + 5, 2 * P + 9 * B + 6}};   // one transfer error in part 2
    honest.corruptOnce = true;
    liar.aichRoot = honest.aichRoot = t.root;
    liar.aichAnswer = honest.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://liar"), liar, QStringLiteral("liar"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), honest, QStringLiteral("honest"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = t.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 51.bin"), sz, h, {sl, sh}));
    QElapsedTimer clock;
    clock.start();
    bool honestBanned = false;
    qint64 offAtMs = -1;
    while (clock.elapsed() < 90000) {
        QTest::qWait(100);
        const QVariantMap d = env.engine->debugInfo(id);
        if (srcInfo(d, QStringLiteral("honest")).banned) honestBanned = true;
        if (offAtMs < 0 && d.value(QStringLiteral("aichOffUnits")).toInt() > 0) {   // [aich-617] part 0; then part 2 can come
            offAtMs = clock.elapsed();
            changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &c) { c.avail.clear(); }, true);
        }
        if (env.info(id).state == TransferState::Completed) break;
    }
    QTest::qWait(500);
    const QVariantMap dbg = env.engine->debugInfo(id);
    if (srcInfo(dbg, QStringLiteral("honest")).banned) honestBanned = true;
    report("rev r4 liar switches AICH off, then one honest transfer error", sz, served(ed), dbg);
    qInfo("rev r4 off+error: AICH off %d (at %lld ms); liar banned %d strikes %d; honest banned %d strikes %d; done %d; status %s",
          int(dbg.value(QStringLiteral("aichOff")).toBool()), offAtMs, int(srcInfo(dbg, QStringLiteral("liar")).banned),
          srcInfo(dbg, QStringLiteral("liar")).strikes, int(honestBanned), srcInfo(dbg, QStringLiteral("honest")).strikes,
          int(env.info(id).state == TransferState::Completed), qPrintable(env.info(id).statusText));
    QVERIFY2(offAtMs >= 0, "the row did not reach its case: AICH was not switched off for part 0 (part 2 waits for it)");
    // [aich-616] r4 known limit of 6.16 (M-1, the consequence of M1; the same in 6.15): with AICH off the black box stays
    // coarse and one bad byte bans. [aich-617] AICH is off for part 0 only, and every eD2k part's black box is block by
    // block: the honest source's one bad block in part 2 costs one strike (under 32 %), not a ban
    QVERIFY(!dbg.value(QStringLiteral("aichOff")).toBool());
    QVERIFY2(!honestBanned, "an honest source was banned for one transfer error after a liar switched AICH off (coarse black box)");
    QCOMPARE(srcInfo(dbg, QStringLiteral("honest")).strikes, 1);
}

// [aich-617] no root, one source, one transfer error in part 1: the part fails (no strike), comes whole again and
// verifies; its black box, block by block (every eD2k part now), proves one bad block of the 53 the source sent there:
// under eMule's 32 %, one strike and no ban. 6.16 recorded the part as one range without a root and banned the source
// for its one bad byte ("any bad byte") once the part verified
void TstEngineAich::noRootTransferErrorStruckNotBanned()
{
    OneSource o(QStringLiteral("aich-noroot-error"), 3 * P + 4321, 6303);
    o.cfg.corrupt = {{P + 5 * B + 1, P + 5 * B + 2}};
    // [aich-617] r2 L-3: the strike on proof has its own log line (the test fails if it does not come)
    QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("black box: unit 9728000 : a strike on proof of a wrong block for")));
    const QString id = o.start(false);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    QTest::qWait(300);   // the black box's verdict
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    report("no root, one transfer error", o.data.size(), served(o.ed), dbg);
    const SrcInfo a = srcInfo(dbg, QStringLiteral("alice"));
    qInfo("no root, one error: alice banned %d strikes %d", int(a.banned), a.strikes);
    QVERIFY2(!a.banned, "a source was banned for one bad block of a part (coarse black box)");
    QCOMPARE(a.strikes, 1);   // on proof, at the verify (none at the failure)
    QCOMPARE(served(o.ed) - o.data.size(), P);
}

// [aich-617] L-2: the bound on the asks for one part. Five sources say the root and answer "none" (queued: they send
// no data); the sender of the bad part does no AICH. At most aichMaxAsks (3) are asked, then the part comes whole
// again. Without the bound all five are asked
void TstEngineAich::asksBounded()
{
    OneSource o(QStringLiteral("aich-asks-bound"), 3 * P + 4321, 6302);
    o.cfg.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};
    o.cfg.aichRoot.clear();
    QList<SearchSource> srcs;
    QStringList uris;
    for (int i = 0; i < 5; ++i) {
        SourceConfig c;
        c.data = o.data;
        c.aichRoot = o.tree.root;
        c.aichAnswer = [](qint64) { return QList<QByteArray>(); };   // "none"
        c.queuedMs = 24 * 3600 * 1000;
        uris << QStringLiteral("ed2k://none%1").arg(i);
        srcs << o.ed->addSource(uris.last(), c, QStringLiteral("none%1").arg(i));
    }
    srcs.prepend(o.ed->addSource(o.uri, o.cfg, QStringLiteral("alice")));
    o.env.engineUp();
    FileHashes h = hashesOf(o.data, 2);
    h.aich = o.tree.root;
    const QString id = o.env.engine->download(req(QStringLiteral("Sample Show - Episode 52.bin"), o.data.size(), h, srcs));
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    int asks = 0;
    for (const QString &u : uris) asks += int(asked(o.ed, u).size());
    report("asks bounded", o.data.size(), served(o.ed), o.env.engine->debugInfo(id));
    QCOMPARE(asks, o.env.tuning.aichMaxAsks);
    QCOMPARE(served(o.ed) - o.data.size(), P);
}

// [aich-617] the bound holds across restarts: the only source says the root and never answers; the program stops while
// it is asked, three times. Its answer went with the connection, so after a restart it may be asked again, but the asks
// made before count: after the third, the part comes whole again. 6.16 started the count again at every start (a
// program restarted often asked the same part for ever)
void TstEngineAich::restartAsksBounded()
{
    OneSource o(QStringLiteral("aich-restart-asks"), 3 * P + 4321, 6304);
    o.cfg.corrupt = {{P + 3 * B + 100, P + 3 * B + 200}};
    o.cfg.aichSilent = true;
    o.env.tuning.aichAnswerMs = 24 * 3600 * 1000;
    const QString id = o.start(true);
    for (int k = 1; k <= o.env.tuning.aichMaxAsks; ++k) {
        QTRY_VERIFY_WITH_TIMEOUT(asked(o.ed, o.uri).size() == k, 30000);
        QCOMPARE(o.env.engine->debugInfo(id).value(QStringLiteral("aichRecovering")).toInt(), 1);
        o.env.engineDown(true);
        if (k == o.env.tuning.aichMaxAsks) o.ed->configs[o.uri].corrupt.clear();   // the whole part then comes right
        o.env.engineUp();
    }
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    report("asks bounded across restarts", o.data.size(), served(o.ed), o.env.engine->debugInfo(id));
    QCOMPARE(int(asked(o.ed, o.uri).size()), o.env.tuning.aichMaxAsks);
}

// [aich-617] a part AICH is off for stays off after a restart. A link's wrong root W ("maker" sends part 1 once, block 4
// wrong, and W is built from that copy with block 10 changed): the recovery keeps block 4 on W's word, block 10 comes
// again from "good" (the test lets it hold block 10 only then), the part fails again: off for part 1. The program
// stops before part 1 comes again; after the start "good" holds everything and sends block 20 wrong once: part 1 fails
// and comes whole again without a recovery (6.16 did not store it per part: it asked "maker" again, recovered the part
// and kept blocks on W's word again)
void TstEngineAich::restartRemembersPartOff()
{
    Env env(QStringLiteral("aich-restart-off"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 6305);
    const qint64 sz = data.size();
    QByteArray sent = data;
    for (qint64 k = P + 4 * B; k < P + 4 * B + 50; ++k) sent[int(k)] = char(sent.at(int(k)) ^ 0x77);
    QByteArray wCopy = sent;
    for (qint64 k = P + 10 * B; k < P + 10 * B + 50; ++k) wCopy[int(k)] = char(wCopy.at(int(k)) ^ 0x33);
    const AichTree w = aichOf(wCopy);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig m, g;
    m.data = sent;
    g.data = data;
    m.pref = g.pref = 1 << 20;
    m.bytesPerSec = g.bytesPerSec = 32 << 20;
    m.avail = {{P, 2 * P}};
    m.stallAfterBytes = true;   // part 1 once, then nothing
    m.stallAt = P;
    m.aichRoot = w.root;
    m.aichAnswer = [sz, w](qint64 part) { return entriesOf(sz, part, w); };
    g.avail = {{0, P}, {2 * P, sz}};
    const QString mu = QStringLiteral("ed2k://maker"), gu = QStringLiteral("ed2k://good");
    const SearchSource sm = ed->addSource(mu, m, QStringLiteral("maker"));
    const SearchSource sg = ed->addSource(gu, g, QStringLiteral("good"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    h.aich = w.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 53.bin"), sz, h, {sm, sg}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("aichRecoveries")).toInt() == 1, 60000);
    changeSource(ed, gu, [](SourceConfig &c) { c.avail = {{0, P}, {P + 10 * B, P + 11 * B}, {2 * P, 3 * P + 4321}}; }, true);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("aichOffUnits")).toInt() == 1, 60000);
    env.engineDown(true);
    ed->configs[mu].avail = {{0, B}};   // it still says W and can be asked, it has nothing of part 1 any more
    ed->configs[gu].avail.clear();
    ed->configs[gu].corrupt = {{P + 20 * B + 5, P + 20 * B + 6}};
    ed->configs[gu].corruptOnce = true;
    env.engineUp();
    QCOMPARE(env.engine->debugInfo(id).value(QStringLiteral("aichOffUnits")).toInt(), 1);   // remembered
    // every part verifies by its part hash; the whole-file check against the wrong root then stops the download (as in
    // wrongRootNeverKeepsWrongBytes): the part file holds the right bytes
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == sz, 60000);
    QTest::qWait(300);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("part off, restart, the part fails again", sz, served(ed), dbg);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);      // this session: block 20
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 0);   // and no recovery for part 1
    QCOMPARE(asked(ed, mu), QList<qint64>{1});                           // asked once, before the stop
    QVERIFY(!srcInfo(dbg, QStringLiteral("good")).banned);
    env.engineDown(true);
    QCOMPARE(readFile(dbg.value(QStringLiteral("partPath")).toString()).left(int(sz)), data);
}

// [aich-617] kept bytes are kept on the root's word after a restart only with their proof: the recovery of part 2
// keeps all blocks but block 3, the program stops, and while it is down one byte of kept block 10 changes on the disk.
// After the start the stored proof of the blocks is checked against the disk: block 10 does not match, so the part's
// kept bytes are held as any bytes nobody vouches for. Block 3 comes, the part fails, a new recovery finds block 10
// bad and it comes again: 2 blocks again, nobody blamed for block 10, recovery stays on for the part. 6.16 took the kept mark as it
// was: the failure counted as one after kept blocks, recovery went off for the download and the whole part came again
void TstEngineAich::restartKeptNeedsProof()
{
    OneSource o(QStringLiteral("aich-restart-proof"), 3 * P + 4321, 6306);
    o.cfg.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};
    o.cfg.stallAfterBytes = true;   // it sends the file once, then nothing
    o.cfg.stallAt = o.data.size();
    const QString id = o.start(true);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("aichRecoveries")).toInt() == 1, 30000);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("held")).toLongLong() == o.data.size() - B, 10000);
    const QString part = o.env.engine->debugInfo(id).value(QStringLiteral("partPath")).toString();
    o.env.engineDown(true);
    {
        QFile f(part);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.seek(2 * P + 10 * B + 7));
        char c = 0;
        QVERIFY(f.getChar(&c));
        QVERIFY(f.seek(2 * P + 10 * B + 7));
        QVERIFY(f.putChar(char(c ^ 0x21)));
    }
    o.ed->configs[o.uri].stallAfterBytes = false;
    o.ed->configs[o.uri].corrupt.clear();
    const qint64 before = served(o.ed);
    o.env.engineUp();
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    QTest::qWait(300);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    report("kept bytes changed on the disk while stopped", o.data.size(), served(o.ed), dbg);
    QCOMPARE(served(o.ed) - before, 2 * B);
    QCOMPARE(dbg.value(QStringLiteral("aichOffUnits")).toInt(), 0);
    QVERIFY(!dbg.value(QStringLiteral("aichOff")).toBool());
    // its one transfer error in block 3 before the stop is proven by the stored black box: one strike, no more
    QCOMPARE(srcInfo(dbg, QStringLiteral("alice")).strikes, 1);
    QVERIFY(!srcInfo(dbg, QStringLiteral("alice")).banned);
}

// [aich-617] the black box survives a restart: every part fails (StrikeRace, no root), the program stops before any
// can verify, and after the start the parts verify with the honest source's bytes: the stored black box proves the
// poisoner's blocks wrong, it is banned. 6.16 did not store the black box: the poisoner went free
void TstEngineAich::restartKeepsBlackBox()
{
    Env env(QStringLiteral("aich-restart-box"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const StrikeRace r;
    ed->hashSetOnFind << qMakePair(P, ed2kParts(r.data));
    const QList<SearchSource> srcs = r.add(ed, QByteArray(), AichTree());
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 54.bin"), r.data.size(), hashesOf(r.data, 2), srcs));
    QTRY_VERIFY_WITH_TIMEOUT(ed->served(r.poison) >= StrikeRace::parts * B, 60000);
    r.grant(ed, r.others);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == int(StrikeRace::parts), 60000);
    QTest::qWait(300);   // the black box's hashes of the last failure
    env.engineDown(true);
    ed->configs[r.poison].stallAt = 0;   // it sends nothing any more
    ed->configs[r.honest].avail.clear();
    env.engineUp();
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), r.data);
    QTest::qWait(300);
    const QVariantMap dbg = env.engine->debugInfo(id);
    const SrcInfo pi = srcInfo(dbg, QStringLiteral("poison")), hi = srcInfo(dbg, QStringLiteral("honest"));
    qInfo("box across a restart: poisoner banned %d; honest banned %d strikes %d; banned %d", int(pi.banned), int(hi.banned), hi.strikes,
          dbg.value(QStringLiteral("banned")).toInt());
    QCOMPARE(dbg.value(QStringLiteral("banned")).toInt(), 1);
    QVERIFY(pi.banned);
    QVERIFY(!hi.banned);
    QCOMPARE(hi.strikes, 0);
}

// [rev-aich-617] reviewer: the cost of "no strike at a failure" without a root. A fast poisoner (48 MB/s, the whole
// file, one bad byte in every even part, every time) and a slow honest source (6 MB/s, the whole file), 16 parts, no
// root. Each part the poisoner writes fails; nobody is struck then (6.16: both senders of a shared part were struck,
// the strike race); the part comes again (whole: no root) from the honest source, verifies, and the black box gives
// the poisoner one strike per part (one bad block of the many it sent: under 32 %): banned at the third verified part.
// What it cost meanwhile is printed; the bound claimed is "each part fails at most once before a proof": at most the
// file once again. The honest source is never struck, the file is right. [aich-617] r3 who holds what is now fixed by
// the row (see below): the poisoner is banned by the isolation rule, the bound is every even part once and one more
void TstEngineAich::revA7FastPoisonerNoRoot()
{
    Env env(QStringLiteral("rev7-fastpoison"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const qint64 parts = 16;
    const QByteArray data = randomBytes(parts * P - 777, 7101);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig bad, good;
    bad.data = good.data = data;
    bad.pref = good.pref = 1 << 20;
    bad.bytesPerSec = 48 << 20;
    good.bytesPerSec = 6 << 20;
    for (qint64 p = 0; p < parts; p += 2) bad.corrupt << qMakePair(p * P + 11 * B + 9, p * P + 11 * B + 10);
    // [aich-617] r3 by construction (it failed once with 13 failures beside two fuzz runs: who wrote which part, and
    // so who fetched a failed part again, was the machine's speed): the poisoner alone holds the even parts, honest the
    // odd ones until the poisoner is banned. Each even part's first copy is the poisoner's alone (a failure, no strike,
    // the part isolated); the poisoner fetching one of them again alone fails again and is banned (a single sender of
    // an isolated part); then honest has everything. At most every even part once, and one more
    for (qint64 p = 0; p < parts; p += 2) bad.avail << qMakePair(p * P, (p + 1) * P);
    for (qint64 p = 1; p < parts; p += 2) good.avail << qMakePair(p * P, qMin((p + 1) * P, sz));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://poison"), bad, QStringLiteral("poison"));
    const SearchSource sg = ed->addSource(QStringLiteral("ed2k://honest"), good, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 71.bin"), sz, hashesOf(data, 2), {sb, sg}));
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("poison")).banned, 60000);
    QCOMPARE(srcInfo(env.engine->debugInfo(id), QStringLiteral("honest")).strikes, 0);
    changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &x) { x.avail.clear(); }, true);
    int honestMost = 0, failuresAtBan = -1;
    qint64 servedAtBan = -1;
    QElapsedTimer clock;
    clock.start();
    while (env.engine->transfer(id).state != TransferState::Completed && clock.elapsed() < 150000) {
        const QVariantMap d = env.engine->debugInfo(id);
        honestMost = qMax(honestMost, srcInfo(d, QStringLiteral("honest")).strikes);
        if (srcInfo(d, QStringLiteral("honest")).banned) break;
        if (failuresAtBan < 0 && srcInfo(d, QStringLiteral("poison")).banned) {
            failuresAtBan = d.value(QStringLiteral("unitFailures")).toInt();
            servedAtBan = served(ed);
        }
        QTest::qWait(50);
    }
    const bool done = env.waitDone(id, 1000);
    QTest::qWait(300);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev a7 fast poisoner, slow honest, no root", sz, served(ed), dbg);
    qInfo("rev a7 fast poisoner: done %d; poisoner banned %d at %d unit failures (%lld bytes served then); honest banned %d, most strikes %d;"
          " unit failures %d; failed bytes %lld (%.2f of the file)",
          int(done), int(srcInfo(dbg, QStringLiteral("poison")).banned), failuresAtBan, servedAtBan, int(srcInfo(dbg, QStringLiteral("honest")).banned),
          honestMost, dbg.value(QStringLiteral("unitFailures")).toInt(), qint64(dbg.value(QStringLiteral("unitFailures")).toInt()) * P,
          double(dbg.value(QStringLiteral("unitFailures")).toInt()) * P / double(sz));
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(srcInfo(dbg, QStringLiteral("poison")).banned);
    QVERIFY2(!srcInfo(dbg, QStringLiteral("honest")).banned, "the honest source was banned");
    QCOMPARE(honestMost, 0);
    QVERIFY2(dbg.value(QStringLiteral("unitFailures")).toInt() <= parts / 2 + 1, "a part failed more than once before the poisoner was banned");
}

// [rev-aich-617] reviewer: a part that can never verify, no root. "liar" holds the first half of part 0 and sends one
// byte of it wrong every time, "honest" holds the rest of the file (and the second half of part 0): part 0 needs both,
// fails every time, and no proof can come. The failures strike nobody up to kFailsNoVerdict (3), then 6.15's rule
// strikes both senders at each failure: both are banned at the 6th failure (6.15: the 3rd) and the download gives up.
// What the row asserts: the download ENDS (completes or gives up) in a bounded number of failures, and the honest
// source is not banned before the liar (an unprovable part: who sent the bad byte cannot be known without a root).
// Kills the mutant "cap removed" (the part fails for ever, nobody is ever struck)
void TstEngineAich::revA7UnverifiablePartEnds()
{
    Env env(QStringLiteral("rev7-unverifiable"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 7102);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig liar, honest;
    liar.data = honest.data = data;
    liar.pref = honest.pref = 1 << 20;
    liar.bytesPerSec = honest.bytesPerSec = 32 << 20;
    liar.avail = {{0, P / 2}};
    liar.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    honest.avail = {{P / 2, sz}};
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://liar"), liar, QStringLiteral("liar"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), honest, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 72.bin"), sz, hashesOf(data, 2), {sl, sh}));
    int failuresAtHonestBan = -1, failuresAtLiarBan = -1;
    QElapsedTimer clock;
    clock.start();
    bool ended = false;
    while (clock.elapsed() < 60000) {
        const QVariantMap d = env.engine->debugInfo(id);
        const int f = d.value(QStringLiteral("unitFailures")).toInt();
        if (failuresAtHonestBan < 0 && srcInfo(d, QStringLiteral("honest")).banned) failuresAtHonestBan = f;
        if (failuresAtLiarBan < 0 && srcInfo(d, QStringLiteral("liar")).banned) failuresAtLiarBan = f;
        const TransferState st = env.engine->transfer(id).state;
        if (st == TransferState::Completed || (failuresAtLiarBan >= 0 && failuresAtHonestBan >= 0)) {
            ended = true;
            break;
        }
        QTest::qWait(50);
    }
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev a7 unverifiable part, no root", sz, served(ed), dbg);
    qInfo("rev a7 unverifiable: ended %d; unit failures %d; liar banned at %d, honest banned at %d; status %s", int(ended),
          dbg.value(QStringLiteral("unitFailures")).toInt(), failuresAtLiarBan, failuresAtHonestBan, qPrintable(env.info(id).statusText));
    QVERIFY2(failuresAtLiarBan >= 0, "the liar of a part that never verifies was never banned: the part fails for ever");
    QVERIFY2(dbg.value(QStringLiteral("unitFailures")).toInt() <= 2 * (3 + 3), "unbounded failures");   // kFailsNoVerdict 3, then 6.15's three strikes
    QVERIFY2(failuresAtHonestBan < 0 || failuresAtHonestBan >= failuresAtLiarBan, "the honest source was banned before the liar");
}

// [rev-aich-617] reviewer: a kill (no clean stop: only what was persisted survives) at each stage of a recovery under a
// right root, with the one source's one transfer error in part 1. After the start: the file ends right, the source is
// not banned and has at most one strike, and it was asked at most aichMaxAsks times in all
void TstEngineAich::revA7KillAtStage_data()
{
    QTest::addColumn<int>("stage");
    QTest::newRow("failed") << 0;     // just after the failure (the black box is being hashed)
    QTest::newRow("asked") << 1;      // recovery data asked, no answer yet
    QTest::newRow("kept") << 2;       // the recovery kept the blocks (its mark maybe not synced yet)
    QTest::newRow("refetched") << 3;  // the bad block came again, the part verified (the black box's verdict pending)
}

void TstEngineAich::revA7KillAtStage()
{
    QFETCH(int, stage);
    OneSource o(QStringLiteral("rev7-kill-%1").arg(stage), 3 * P + 4321, 7110 + stage);
    o.cfg.corrupt = {{P + 3 * B + 100, P + 3 * B + 200}};
    o.cfg.aichDelayMs = 1500;
    o.cfg.bytesPerSec = 16 << 20;
    const QString id = o.start(true);
    auto dbgInt = [&](const char *k) { return o.env.engine->debugInfo(id).value(QLatin1String(k)).toLongLong(); };
    switch (stage) {
    case 0: QTRY_VERIFY_WITH_TIMEOUT(dbgInt("unitFailures") >= 1, 30000); break;
    case 1: QTRY_VERIFY_WITH_TIMEOUT(asked(o.ed, o.uri).size() >= 1, 30000); break;
    case 2: QTRY_VERIFY_WITH_TIMEOUT(dbgInt("aichRecoveries") >= 1, 30000); break;
    default: QTRY_VERIFY_WITH_TIMEOUT(dbgInt("verified") >= 2 * P, 30000); break;
    }
    o.env.engineDown(false);
    o.ed->configs[o.uri].corrupt.clear();
    o.env.engineUp();
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    QTest::qWait(300);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    report(qPrintable(QStringLiteral("rev a7 killed at stage %1").arg(stage)), o.data.size(), served(o.ed), dbg);
    const SrcInfo a = srcInfo(dbg, QStringLiteral("alice"));
    qInfo("rev a7 kill %d: alice banned %d strikes %d; asked %d; served %lld", stage, int(a.banned), a.strikes, int(asked(o.ed, o.uri).size()), served(o.ed));
    QVERIFY(!a.banned);
    QVERIFY(a.strikes <= 1);
    QVERIFY(int(asked(o.ed, o.uri).size()) <= o.env.tuning.aichMaxAsks);
}

// [rev-aich-617] reviewer: a state with every new field damaged (wrong types, negative and huge numbers, units and
// ranges beyond the file, bad hex, an empty key, 6.16's plain-number aichWait): loaded without a crash, nothing of it
// used against the honest source, the download ends right. [aich-617] r2 also entries under alice's own key that do not
// fit (a hash not 20 bytes, a range beyond the part, a "block by block" entry that is not cut at a block, ranges out of
// order): dropped. (An entry that fits, under a real source's key, with a wrong 20-byte hash cannot be told from a
// true one and would strike or ban it: the state is the program's own, written by it)
void TstEngineAich::revA7CraftedState()
{
    OneSource o(QStringLiteral("rev7-crafted"), 3 * P + 4321, 7120);
    o.cfg.corrupt = {{P + 3 * B + 100, P + 3 * B + 200}};
    o.cfg.queuedMs = 600000;   // nothing before the restart
    const QString id = o.start(true);
    QString aliceKey;   // [aich-617] r2
    QTRY_VERIFY_WITH_TIMEOUT(!(aliceKey = [&] {
        for (const QVariant &v : o.env.engine->debugInfo(id).value(QStringLiteral("sources")).toList())
            if (v.toMap().value(QStringLiteral("key")).toString().contains(QLatin1String("alice"))) return v.toMap().value(QStringLiteral("key")).toString();
        return QString();
    }()).isEmpty(), 10000);
    o.env.engineDown(true);
    QSqlQuery q = o.env.db->exec(QStringLiteral("SELECT engine_state FROM downloads WHERE id=?"), {id});
    QVERIFY(q.next());
    QVariantMap st = QCborValue::fromCbor(q.value(0).toByteArray()).toVariant().toMap();
    QVariantList many;
    for (int i = 0; i < 5000; ++i) many << QStringLiteral("ed2k|x%1").arg(i);
    st.insert(QStringLiteral("aichWait"), QVariantList{QStringLiteral("x"), qint64(-1), P + 1, 2 * P,
                                                       QVariantMap{{QStringLiteral("u"), P}, {QStringLiteral("n"), -7}, {QStringLiteral("a"), many}},
                                                       QVariantMap{{QStringLiteral("u"), 99 * P}, {QStringLiteral("n"), 5}},
                                                       QVariantMap{{QStringLiteral("u"), QStringLiteral("zz")}, {QStringLiteral("n"), qint64(1) << 40}},
                                                       QVariantMap{{QStringLiteral("n"), 1}}});
    st.insert(QStringLiteral("aichOffUnits"), QVariantList{-P, qint64(1), 100 * P, QStringLiteral("p")});
    QVariantList hs;
    for (int i = 0; i < 53; ++i) hs << QStringLiteral("zz%1").arg(i);
    st.insert(QStringLiteral("aichKept"), QVariantList{QVariantMap{{QStringLiteral("u"), P}, {QStringLiteral("r"), QVariantList{QVariantList{P, P + 5 * B}}},
                                                                   {QStringLiteral("h"), hs}}});
    const QVariantList r1{QVariantList{2 * P, 2 * P + B}, QVariantList{qint64(1) << 50, (qint64(1) << 50) + 5}};
    st.insert(QStringLiteral("blackBox"),
              QVariantList{QVariantMap{{QStringLiteral("u"), -1}, {QStringLiteral("e"), QVariantList{QVariantMap{{QStringLiteral("k"), QStringLiteral("ed2k|n1")},
                                                                                                                 {QStringLiteral("r"), QVariantList{QVariantList{0, 1}}},
                                                                                                                 {QStringLiteral("h"), QVariantList{QStringLiteral("00")}}}}}},
                           QVariantMap{{QStringLiteral("u"), P}, {QStringLiteral("e"), QVariantList{QVariantMap{{QStringLiteral("k"), QString()},
                                                                                                                {QStringLiteral("r"), QVariantList{QVariantList{P, P + 1}}},
                                                                                                                {QStringLiteral("h"), QVariantList{QStringLiteral("00")}}}}}},
                           QVariantMap{{QStringLiteral("u"), 2 * P}, {QStringLiteral("e"), QVariantList{QVariantMap{{QStringLiteral("k"), QStringLiteral("ed2k|nobody")},
                                                                                                                    {QStringLiteral("b"), true},
                                                                                                                    {QStringLiteral("r"), r1},
                                                                                                                    {QStringLiteral("h"), QVariantList{QStringLiteral("aa"), QStringLiteral("bb")}}}}}},
                           // [aich-617] r2 under alice's own key, each would ban her if used: a hash that is not 20
                           // bytes, a range across the part's end, a "block by block" entry whose range is the whole part
                           QVariantMap{{QStringLiteral("u"), P}, {QStringLiteral("e"), QVariantList{
                               QVariantMap{{QStringLiteral("k"), aliceKey}, {QStringLiteral("r"), QVariantList{QVariantList{P + B, P + 2 * B}}},
                                           {QStringLiteral("h"), QVariantList{QStringLiteral("aa")}}},
                               QVariantMap{{QStringLiteral("k"), aliceKey}, {QStringLiteral("r"), QVariantList{QVariantList{2 * P - 10, 2 * P + 10}}},
                                           {QStringLiteral("h"), QVariantList{QString(40, QLatin1Char('a'))}}},
                               QVariantMap{{QStringLiteral("k"), aliceKey}, {QStringLiteral("b"), true}, {QStringLiteral("r"), QVariantList{QVariantList{P, 2 * P}}},
                                           {QStringLiteral("h"), QVariantList{QString(40, QLatin1Char('b'))}}},
                               QVariantMap{{QStringLiteral("k"), aliceKey}, {QStringLiteral("r"), QVariantList{QVariantList{P + 9 * B, P + 8 * B}}},
                                           {QStringLiteral("h"), QVariantList{QString(40, QLatin1Char('c'))}}}}}},
                           QStringLiteral("junk")});
    st.insert(QStringLiteral("failsNoVerdict"), QVariantMap{{QStringLiteral("abc"), 5}, {QStringLiteral("-9"), -3}, {QString::number(2 * P), 99999}});
    st.insert(QStringLiteral("aichRoot"), QString::fromLatin1(o.tree.root.toHex()));
    bool ok = false;
    o.env.db->exec(QStringLiteral("UPDATE downloads SET engine_state=? WHERE id=?"), {QCborValue::fromVariant(st).toCbor(), id}, &ok);
    QVERIFY(ok);
    o.ed->configs[o.uri].queuedMs = 0;
    o.env.engineUp();
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    QTest::qWait(300);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    report("rev a7 crafted state", o.data.size(), served(o.ed), dbg);
    const SrcInfo a = srcInfo(dbg, QStringLiteral("alice"));
    qInfo("rev a7 crafted: alice banned %d strikes %d; asked %d; recoveries %d", int(a.banned), a.strikes, int(asked(o.ed, o.uri).size()),
          dbg.value(QStringLiteral("aichRecoveries")).toInt());
    QVERIFY(!a.banned);
    QVERIFY(a.strikes <= 1);
}

// [rev-aich-617] reviewer: pickChunk's keep-out trusts a source's map. "h1" has the first half of part 0 and parts 1
// and 2, "h2" the second half of part 0; h1 sends one byte of part 0 wrong once: part 0 fails and is isolated. "claim"
// says it has the whole file but answers every request "range not available" and keeps saying it has it (an eD2k
// source whose part map lies). While it is ready, it "holds what the part needs", so h1 and h2 are kept out of part 0;
// it is asked, says no, pauses (at most 10 s), is asked again: part 0 never comes. Three rules hold it: issue() makes
// it the owner of the isolated part at its first request (it has "the whole unit") and only a request timeout gives
// that up, not "range not available"; the keep-out (6.16 r4, 6.17 "holds what the part needs") and [engine-3] ("from
// a DIFFERENT source when one is ready", 6.15) count it as a ready holder. A scratch fix of all three (the owner given
// up at "range not available", a source in such a pause, naPauses > 0, not counted by either loop) ends it, the
// pickChunk rows stay green. Pre-existing (6.15 has the owner and [engine-3]): not an AICH regression. The download
// must end. [aich-617] r2 the fix (as the scratch fix, and issue() makes no source in such a pause the owner): green
void TstEngineAich::revA7ClaimerHoldsIsolatedPart()
{
    Env env(QStringLiteral("rev7-claimer"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7130);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig h1, h2, cl;
    h1.data = h2.data = cl.data = data;
    h1.pref = h2.pref = cl.pref = 1 << 20;
    h1.bytesPerSec = h2.bytesPerSec = 32 << 20;
    h1.avail = {{0, P / 2}, {P, sz}};
    h1.corrupt = {{2 * B + 3, 2 * B + 4}};
    h1.corruptOnce = true;
    h2.avail = {{P / 2, P}};
    cl.missing = {{0, sz}};
    cl.missingStays = true;
    const SearchSource s1 = ed->addSource(QStringLiteral("ed2k://h1"), h1, QStringLiteral("h1"));
    const SearchSource s2 = ed->addSource(QStringLiteral("ed2k://h2"), h2, QStringLiteral("h2"));
    const SearchSource s3 = ed->addSource(QStringLiteral("ed2k://claim"), cl, QStringLiteral("claim"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 73.bin"), sz, hashesOf(data, 2), {s1, s2, s3}));
    const bool done = env.waitDone(id, 40000);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev a7 a source whose map lies holds an isolated part", sz, served(ed), dbg);
    qInfo("rev a7 claimer: done %d; verified %lld of %lld; unit failures %d; claim asked %d times (not available %d); status %s", int(done),
          dbg.value(QStringLiteral("verified")).toLongLong(), sz, dbg.value(QStringLiteral("unitFailures")).toInt(),
          [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://claim")) n += int(x->requests.size()); return n; }(),
          [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://claim")) n += x->notAvailable; return n; }(),
          qPrintable(env.info(id).statusText));
    QVERIFY2(dbg.value(QStringLiteral("unitFailures")).toInt() >= 1, "the row did not reach its case: part 0 did not fail");
    // pre-existing: 6.15's [engine-3] rule ("re-fetched from a DIFFERENT source when one is ready") kept h1 and h2 out
    // the same way; 6.16 r4's and 6.17's keep-out added to it. [aich-617] r2 fixed
    QVERIFY2(done, "an isolated part never comes: a source whose map lies keeps the partial holders out");
}

// [rev-aich-617] reviewer: the bound of revA7UnverifiablePartEnds holds across a stop: the program stops (cleanly)
// after part 0 failed twice; after the start the failures counted before it count (stored "failsNoVerdict"): the
// liar is banned at the 6th failure in all, not at the 6th after the start. Kills the mutant "failsNoVerdict not
// loaded" (no other row does)
void TstEngineAich::revA7UnverifiableAcrossRestart()
{
    Env env(QStringLiteral("rev7-unverifiable-restart"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 7103);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig liar, honest;
    liar.data = honest.data = data;
    liar.pref = honest.pref = 1 << 20;
    liar.bytesPerSec = honest.bytesPerSec = 32 << 20;
    liar.avail = {{0, P / 2}};
    liar.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    honest.avail = {{P / 2, sz}};
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://liar"), liar, QStringLiteral("liar"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), honest, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 74.bin"), sz, hashesOf(data, 2), {sl, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 2, 30000);
    const int before = env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt();
    QTest::qWait(300);   // the black box of the last failure
    env.engineDown(true);
    env.engineUp();
    int failuresAtLiarBan = -1;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 60000 && failuresAtLiarBan < 0) {
        const QVariantMap d = env.engine->debugInfo(id);
        if (srcInfo(d, QStringLiteral("liar")).banned) failuresAtLiarBan = before + d.value(QStringLiteral("unitFailures")).toInt();
        QTest::qWait(50);
    }
    qInfo("rev a7 unverifiable across a stop: %d failures before it; liar banned at %d failures in all", before, failuresAtLiarBan);
    QVERIFY2(failuresAtLiarBan >= 0, "the liar was never banned");
    QVERIFY2(failuresAtLiarBan <= 6, "the failures without a verdict counted again from 0 after the stop");
}

// [aich-617] r2 the black box's cap on a sender's ranges (lowered to 2 through the tuning): "a" sent part 0 in three
// pieces (it cannot be recorded), "b" in two, "c" in one and one byte of it wrong once. The failure strikes "a" alone
// (no proof can come for it), "b" and "c" are recorded; once the part verifies the black box proves c's block wrong (a
// strike) and b's right. 6.17 r1 struck all three at the failure when one could not be recorded. Each source sends its
// share of the first attempt and stops until the strikes were read
void TstEngineAich::boxCapPerSender()
{
    Env env(QStringLiteral("aich-boxcap"));
    tune(env);
    env.tuning.blackBoxMaxRanges = 2;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6401);
    const qint64 sz = data.size(), E = P / 8;
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b, c;
    a.data = b.data = c.data = data;
    a.pref = b.pref = c.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = c.bytesPerSec = 32 << 20;
    a.avail = {{0, E}, {2 * E, 3 * E}, {4 * E, 5 * E}};
    b.avail = {{E, 2 * E}, {3 * E, 4 * E}};
    c.avail = {{5 * E, sz}};
    c.corrupt = {{5 * E + B + 3, 5 * E + B + 4}};
    c.corruptOnce = true;
    a.stallAfterBytes = b.stallAfterBytes = c.stallAfterBytes = true;
    a.stallAt = 3 * E;
    b.stallAt = 2 * E;
    c.stallAt = sz - 5 * E;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    const SearchSource sc = ed->addSource(QStringLiteral("ed2k://c"), c, QStringLiteral("c"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 81.bin"), sz, hashesOf(data, 2), {sa, sb, sc}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 30000);
    QVariantMap d = env.engine->debugInfo(id);
    qInfo("box cap: at the failure a %d b %d c %d strikes", srcInfo(d, QStringLiteral("a")).strikes, srcInfo(d, QStringLiteral("b")).strikes,
          srcInfo(d, QStringLiteral("c")).strikes);
    QCOMPARE(srcInfo(d, QStringLiteral("a")).strikes, 1);   // three pieces: not recorded, struck now (6.15's rule for it)
    QCOMPARE(srcInfo(d, QStringLiteral("b")).strikes, 0);   // recorded: judged on proof
    QCOMPARE(srcInfo(d, QStringLiteral("c")).strikes, 0);
    for (const char *u : {"ed2k://a", "ed2k://b", "ed2k://c"})
        changeSource(ed, QLatin1String(u), [](SourceConfig &x) { x.stallAfterBytes = false; }, false);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("c")).strikes == 1, 10000);   // the verdict
    d = env.engine->debugInfo(id);
    report("black box cap per sender", sz, served(ed), d);
    QCOMPARE(srcInfo(d, QStringLiteral("a")).strikes, 1);
    QCOMPARE(srcInfo(d, QStringLiteral("b")).strikes, 0);
    QCOMPARE(srcInfo(d, QStringLiteral("c")).strikes, 1);
    for (const char *k : {"a", "b", "c"}) QVERIFY(!srcInfo(d, QLatin1String(k)).banned);
}

// [aich-617] r2 the check of kept bytes after a restart (checkKeptProof) and a failure of the part while it runs. As
// restartAfterRecovery: alice sent the file with block 3 of part 2 wrong, the recovery kept the other 52 blocks, stop.
// After the start the check is held (the test seam keptProofHold); block 3 comes from "bob" (alice has every byte but
// it now), wrong: the part fails, alice answers no recovery data, and the whole part comes again, alice's 52 blocks
// at once, bob's block 3 waits. Then the check ends: the bytes it would mark kept are a fresh copy nobody proved (the
// proof was of the old ones). They must not be marked (r1 checked only that they were held: marked, a later failure
// counted as one "after kept blocks", its senders not blamed)
void TstEngineAich::restartKeptFailsWhileChecked()
{
    OneSource o(QStringLiteral("aich-restart-race"), 3 * P + 4321, 6402);
    const qint64 sz = o.data.size();
    o.cfg.corrupt = {{2 * P + 3 * B + 100, 2 * P + 3 * B + 200}};
    o.cfg.stallAfterBytes = true;
    o.cfg.stallAt = sz;
    SourceConfig bob = o.cfg;
    bob.aichRoot.clear();
    bob.aichAnswer = nullptr;
    bob.avail = {{2 * P + 3 * B, 2 * P + 4 * B}};
    bob.corrupt = {{2 * P + 3 * B + 5, 2 * P + 3 * B + 6}};
    bob.corruptOnce = false;
    bob.stallAfterBytes = true;
    bob.stallAt = 0;
    bob.queuedMs = 600000;   // nothing before the stop
    const SearchSource sb = o.ed->addSource(QStringLiteral("ed2k://bob"), bob, QStringLiteral("bob"));
    const SearchSource sa = o.ed->addSource(o.uri, o.cfg, QStringLiteral("alice"));
    o.env.engineUp();
    FileHashes h = hashesOf(o.data, 2);
    h.aich = o.tree.root;
    const QString id = o.env.engine->download(req(QStringLiteral("Sample Show - Episode 82.bin"), sz, h, {sa, sb}));
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("aichRecoveries")).toInt() == 1, 30000);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("held")).toLongLong() == sz - B, 10000);
    o.env.engineDown(true);
    SourceConfig &a2 = o.ed->configs[o.uri];
    a2.stallAfterBytes = false;
    a2.corrupt.clear();
    a2.avail = {{0, 2 * P + 3 * B}, {2 * P + 4 * B, sz}};
    a2.aichAnswer = [](qint64) { return QList<QByteArray>(); };   // "none"
    SourceConfig &b2 = o.ed->configs[QStringLiteral("ed2k://bob")];
    b2.queuedMs = 0;
    b2.stallAt = B;   // block 3 once (wrong), then nothing
    o.env.tuning.keptProofHold = true;
    o.env.engineUp();
    QCOMPARE(o.env.engine->debugInfo(id).value(QStringLiteral("aichKeptUnits")).toInt(), 0);
    const int failuresBefore = o.env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt();
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == failuresBefore + 1, 30000);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("held")).toLongLong() == sz - B, 30000);
    QCOMPARE(o.env.engine->debugInfo(id).value(QStringLiteral("keptProofChecks")).toInt(), 0);   // still held
    o.env.tuning.keptProofHold = false;
    o.env.engine->setTuning(o.env.tuning);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("keptProofChecks")).toInt() == 1, 10000);
    QCOMPARE(o.env.engine->debugInfo(id).value(QStringLiteral("aichKeptUnits")).toInt(), 0);   // the fresh copy is not "kept"
    changeSource(o.ed, QStringLiteral("ed2k://bob"), [](SourceConfig &x) { x.corrupt.clear(); x.stallAfterBytes = false; }, false);
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    report("a part fails while its kept bytes are checked after a restart", sz, served(o.ed), dbg);
    QVERIFY(!srcInfo(dbg, QStringLiteral("alice")).banned);
    QCOMPARE(dbg.value(QStringLiteral("aichOffUnits")).toInt(), 0);
}

// [aich-617] r2 going back to 6.16 and coming again: the parts waiting for recovery data are stored twice, under
// "aichWait2" (with the sources asked and the asks made) and under "aichWait" in 6.16's form, the part numbers alone,
// which 6.16 reads (it took r1's maps there as part 0). A state as 6.16 writes it (no "aichWait2") is read too: the
// recovery goes on after the start, the part's good blocks are kept
void TstEngineAich::restartWaitBothForms()
{
    OneSource o(QStringLiteral("aich-wait-forms"), 3 * P + 4321, 6403);
    o.cfg.corrupt = {{P + 3 * B + 100, P + 3 * B + 200}};
    o.cfg.aichSilent = true;
    o.env.tuning.aichAnswerMs = 600000;
    const QString id = o.start(true);
    QTRY_VERIFY_WITH_TIMEOUT(!asked(o.ed, o.uri).isEmpty(), 30000);
    QTRY_VERIFY_WITH_TIMEOUT(o.env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == o.data.size() - P, 30000);
    o.env.engineDown(true);
    QSqlQuery q = o.env.db->exec(QStringLiteral("SELECT engine_state FROM downloads WHERE id=?"), {id});
    QVERIFY(q.next());
    QVariantMap st = QCborValue::fromCbor(q.value(0).toByteArray()).toVariant().toMap();
    // 6.16's reading: each entry of "aichWait" as a number
    const QVariantList old = st.value(QStringLiteral("aichWait")).toList();
    QCOMPARE(old.size(), 1);
    QVERIFY(old.at(0).typeId() != QMetaType::QVariantMap);
    QCOMPARE(old.at(0).toLongLong(), P);
    const QVariantList now = st.value(QStringLiteral("aichWait2")).toList();
    QCOMPARE(now.size(), 1);
    QCOMPARE(now.at(0).toMap().value(QStringLiteral("u")).toLongLong(), P);
    // as 6.16 writes it
    st.remove(QStringLiteral("aichWait2"));
    bool ok = false;
    o.env.db->exec(QStringLiteral("UPDATE downloads SET engine_state=? WHERE id=?"), {QCborValue::fromVariant(st).toCbor(), id}, &ok);
    QVERIFY(ok);
    const qint64 before = served(o.ed);
    o.ed->configs[o.uri].aichSilent = false;
    o.ed->configs[o.uri].corrupt.clear();
    o.env.tuning.aichAnswerMs = 3000;
    o.env.engineUp();
    QVERIFY2(o.env.waitDone(id, 60000), qPrintable(o.env.info(id).statusText));
    QCOMPARE(readFile(o.env.info(id).savePath), o.data);
    const QVariantMap dbg = o.env.engine->debugInfo(id);
    report("aichWait in 6.16's form", o.data.size(), served(o.ed), dbg);
    QCOMPARE(dbg.value(QStringLiteral("aichRecoveries")).toInt(), 1);
    QCOMPARE(served(o.ed) - before, B);
}

// [aich-617] r2 one bad block is a strike, never a ban by itself: "tiny" holds block 5 of part 0 alone and sends it
// wrong once, "honest" the rest. The part fails, comes again (no root: whole), verifies; the black box proves tiny's
// first block wrong. All tiny sent in the file is that block twice: by the share rule alone (eMule's, 6.16) it is
// banned (one bad block of two, 50 % > 32 %); from 6.17 r2 the share rule bans only from the second bad block on
void TstEngineAich::oneBadBlockNeverBans_data()
{
    QTest::addColumn<int>("blocks");   // [aich-617] r3 L-r2-a: two bad blocks of one failure do ban by share
    QTest::newRow("one") << 1;
    QTest::newRow("two") << 2;
}

void TstEngineAich::oneBadBlockNeverBans()
{
    QFETCH(int, blocks);
    Env env(QStringLiteral("aich-oneblock-%1").arg(blocks));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 6404);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig t, g;
    t.data = g.data = data;
    t.pref = g.pref = 1 << 20;
    t.bytesPerSec = g.bytesPerSec = 32 << 20;
    t.avail = {{5 * B, (5 + blocks) * B}};
    t.corrupt = {{5 * B + 7, 5 * B + 8}, {6 * B + 7, 6 * B + 8}};
    t.corruptOnce = true;
    g.avail = {{0, 5 * B}, {(5 + blocks) * B, sz}};
    const SearchSource st = ed->addSource(QStringLiteral("ed2k://tiny"), t, QStringLiteral("tiny"));
    const SearchSource sg = ed->addSource(QStringLiteral("ed2k://honest"), g, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 83.bin"), sz, hashesOf(data, 2), {st, sg}));
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("tiny")).strikes >= 1
                                 || srcInfo(env.engine->debugInfo(id), QStringLiteral("tiny")).banned, 10000);   // the verdict
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("one bad block, all a source sent", sz, served(ed), dbg);
    const SrcInfo ti = srcInfo(dbg, QStringLiteral("tiny"));
    qInfo("one bad block: tiny banned %d strikes %d; unit failures %d", int(ti.banned), ti.strikes, dbg.value(QStringLiteral("unitFailures")).toInt());
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);
    if (blocks == 2) {   // two bad blocks of four it sent: 50 % > 32 %, banned
        QVERIFY2(ti.banned, "two bad blocks, half of what it sent, did not ban by share");
        return;
    }
    QVERIFY2(!ti.banned, "banned for one bad block by the share rule");
    QCOMPARE(ti.strikes, 1);
    QCOMPARE(srcInfo(dbg, QStringLiteral("honest")).strikes, 0);
}

// [aich-617] r2 L-4: a part that cannot verify for a while (no root): "liar" holds its first half and sends one byte of
// it wrong every time, "honest" the second half. Failures 1 to 3 strike nobody (kFailsNoVerdict), 4 and 5 strike both
// (6.15's rule): 2 strikes each. The liar has sent all it will (5 halves), then "honest" gets the whole part and it
// verifies: the black box proves honest's bytes right, and it is forgiven both strikes (6.17 r1: one, a set per part).
// With a restart between (the strikes stored: "struck"): the same (r1 did not store them, never forgiven)
void TstEngineAich::struckForgivenAsOften_data()
{
    QTest::addColumn<bool>("restart");
    QTest::newRow("running") << false;
    QTest::newRow("restart") << true;
}

void TstEngineAich::struckForgivenAsOften()
{
    QFETCH(bool, restart);
    Env env(QStringLiteral("aich-struck-%1").arg(int(restart)));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;   // the liar's last request (it sends nothing more) goes to the honest source
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6405);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig liar, honest;
    liar.data = honest.data = data;
    liar.pref = honest.pref = 1 << 20;
    liar.bytesPerSec = honest.bytesPerSec = 32 << 20;
    liar.avail = {{0, P / 2}};
    liar.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    liar.stallAfterBytes = true;
    liar.stallAt = 5 * (P / 2);                // its half five times
    honest.avail = {{P / 2, sz}};
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://liar"), liar, QStringLiteral("liar"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), honest, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 84.bin"), sz, hashesOf(data, 2), {sl, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 5, 60000);
    QVariantMap d = env.engine->debugInfo(id);
    QCOMPARE(srcInfo(d, QStringLiteral("honest")).strikes, 2);
    QCOMPARE(srcInfo(d, QStringLiteral("liar")).strikes, 2);
    if (restart) {
        QTest::qWait(300);   // the black box of the last failure
        env.engineDown(true);
        ed->configs[QStringLiteral("ed2k://honest")].avail.clear();
        ed->configs[QStringLiteral("ed2k://liar")].stallAt = 0;   // nothing after the start
        env.engineUp();
        QCOMPARE(srcInfo(env.engine->debugInfo(id), QStringLiteral("honest")).strikes, 2);   // stored
    } else {
        changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &x) { x.avail.clear(); }, true);
    }
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("honest")).strikes == 0, 10000);   // the verdict
    d = env.engine->debugInfo(id);
    report(restart ? "strikes of a part forgiven as often, over a restart" : "strikes of a part forgiven as often", sz, served(ed), d);
    QCOMPARE(srcInfo(d, QStringLiteral("honest")).strikes, 0);
    QVERIFY(!srcInfo(d, QStringLiteral("honest")).banned);
    QCOMPARE(srcInfo(d, QStringLiteral("liar")).strikes, 2);   // struck at the failures: no second strike on proof
}

// [rev-aich-617 r2] reviewer: round 2 lets a source give up an isolated part it owns by answering "range not
// available" (no timeout, no failure counted, no pause after the first one). "poison" says it has the whole file,
// sends block 5 of part 0 wrong every time and answers "not available" for the second half of part 0 (its map keeps
// saying it has it); "honest" has the whole file and sends only right bytes. Part 0 fails; poison owns the re-fetch
// (it has "the whole part"), sends the first half, gives the part up at the second, and honest fills the rest: two
// senders, no isolation ban for poison, no strike (proof only); and again. Without a proof after kFailsNoVerdict (3)
// failures 6.15's strike at each failure hits both senders: honest is banned with poison, though part 0 verifies
// from honest alone. Before round 2 poison could do the same by letting its request for the second half time out
// (6.16 r2: a timeout gives the part up; its requests for the first half end well, so its failure count starts again
// each round and it is never closed): row noRootTimeout, slower (one timeout a round). Asserted: honest is never
// banned, the download ends
void TstEngineAich::revR2PoisonerShedsOwnership_data()
{
    QTest::addColumn<bool>("withRoot");
    QTest::addColumn<bool>("byTimeout");   // gives the part up by letting its request time out (6.16 r2 on), not by "not available"
    QTest::newRow("noRoot") << false << false;
    QTest::newRow("root") << true << false;
    QTest::newRow("noRootTimeout") << false << true;
}

void TstEngineAich::revR2PoisonerShedsOwnership()
{
    QFETCH(bool, withRoot);
    QFETCH(bool, byTimeout);
    Env env(QStringLiteral("rev7r2-shed-%1-%2").arg(int(withRoot)).arg(int(byTimeout)));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7201);
    const qint64 sz = data.size();
    const AichTree t = aichOf(data);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig po, ho;
    po.data = ho.data = data;
    po.pref = ho.pref = 1 << 20;
    po.bytesPerSec = 32 << 20;
    ho.bytesPerSec = 8 << 20;
    po.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    if (byTimeout) {
        po.stallRanges = {{P / 2, P}};
    } else {
        po.missing = {{P / 2, P}};
        po.missingStays = true;
    }
    if (withRoot) {
        po.aichRoot = ho.aichRoot = t.root;
        po.aichAnswer = ho.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    }
    const SearchSource sp = ed->addSource(QStringLiteral("ed2k://poison"), po, QStringLiteral("poison"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    if (withRoot) h.aich = t.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 81.bin"), sz, h, {sp, sh}));
    int honestBanAt = -1, poisonBanAt = -1, honestMost = 0;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 90000 && env.engine->transfer(id).state != TransferState::Completed) {
        const QVariantMap d = env.engine->debugInfo(id);
        const int f = d.value(QStringLiteral("unitFailures")).toInt();
        honestMost = qMax(honestMost, srcInfo(d, QStringLiteral("honest")).strikes);
        if (honestBanAt < 0 && srcInfo(d, QStringLiteral("honest")).banned) honestBanAt = f;
        if (poisonBanAt < 0 && srcInfo(d, QStringLiteral("poison")).banned) poisonBanAt = f;
        if (honestBanAt >= 0) break;
        QTest::qWait(50);
    }
    const bool done = env.waitDone(id, 500);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report(qPrintable(QStringLiteral("rev r2 poisoner sheds ownership (root %1)").arg(int(withRoot))), sz, served(ed), dbg);
    qInfo("rev r2 shed (root %d): done %d; unit failures %d; poison banned at %d, honest banned at %d (most strikes %d); status %s", int(withRoot),
          int(done), dbg.value(QStringLiteral("unitFailures")).toInt(), poisonBanAt, honestBanAt, honestMost, qPrintable(env.info(id).statusText));
    QVERIFY2(dbg.value(QStringLiteral("unitFailures")).toInt() >= 1, "the row did not reach its case: part 0 never failed");
    // [aich-617] r3 fixed: a source that gives up the part it owns is kept out of it while honest can fetch it
    // (giveUpUnits): one more failure at most, then the part comes from honest alone
    QVERIFY2(dbg.value(QStringLiteral("unitFailures")).toInt() <= 2, "the poisoner shared more than one re-fetch with the honest source");
    QCOMPARE(honestMost, 0);
    QVERIFY2(honestBanAt < 0, "the honest source was banned: a poisoner that gives up the isolated part shares every re-fetch with it");
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [aich-617] r3 (b) two poisoners that hand the part to each other: both say they have the whole file, send block 5 of
// part 0 wrong every time and answer "not available" for its second half; "honest" has everything. Each one that owns
// the re-fetch and gives it up is kept out of the part while another source can fetch it (giveUpUnits), so the part
// is shared with honest at most once per giver; then it comes from honest alone. Honest is never struck, the
// download ends right. (d) two that both give up are both kept out only while a third can fetch the part; with no
// third, each may own it again, and the part simply waits: neither can deliver what it refuses, nobody is struck
void TstEngineAich::colludersGiveUpInTurn()
{
    Env env(QStringLiteral("aich-colluders"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 6501);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig p1, p2, ho;
    p1.data = p2.data = ho.data = data;
    p1.pref = p2.pref = ho.pref = 1 << 20;
    p1.bytesPerSec = p2.bytesPerSec = 32 << 20;
    ho.bytesPerSec = 8 << 20;
    p1.corrupt = p2.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    p1.missing = p2.missing = {{P / 2, P}};
    p1.missingStays = p2.missingStays = true;
    const SearchSource s1 = ed->addSource(QStringLiteral("ed2k://p1"), p1, QStringLiteral("p1"));
    const SearchSource s2 = ed->addSource(QStringLiteral("ed2k://p2"), p2, QStringLiteral("p2"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 85.bin"), sz, hashesOf(data, 2), {s1, s2, sh}));
    int honestMost = 0;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 90000 && env.engine->transfer(id).state != TransferState::Completed) {
        honestMost = qMax(honestMost, srcInfo(env.engine->debugInfo(id), QStringLiteral("honest")).strikes);
        QTest::qWait(50);
    }
    QVERIFY2(env.waitDone(id, 1000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("two poisoners give the part up in turn", sz, served(ed), dbg);
    qInfo("colluders: unit failures %d; honest most strikes %d; p1 banned %d strikes %d; p2 banned %d strikes %d",
          dbg.value(QStringLiteral("unitFailures")).toInt(), honestMost, int(srcInfo(dbg, QStringLiteral("p1")).banned),
          srcInfo(dbg, QStringLiteral("p1")).strikes, int(srcInfo(dbg, QStringLiteral("p2")).banned), srcInfo(dbg, QStringLiteral("p2")).strikes);
    QCOMPARE(honestMost, 0);
    QVERIFY(!srcInfo(dbg, QStringLiteral("honest")).banned);
    QVERIFY2(dbg.value(QStringLiteral("unitFailures")).toInt() <= 3, "the givers shared more re-fetches with honest than one each");   // kFailsNoVerdict
}

// [aich-617] r3 (c) an honest source whose map runs ahead of its data: "lag" says it has the whole file but answers
// "not available" for the second half of part 0 until it has it, and sends one byte of block 5 wrong once (a transfer
// error); "half" has the second half of part 0 and sends it once. Part 0 fails; lag owns the re-fetch (the only one
// with "the whole part"), sends the first half, gives the part up at the second: kept out of it while another source
// can fetch it. "half" is such a source but stalls; its requests time out, it is closed after three, and lag (which
// meanwhile has its data) fetches the rest. The mark keeps a giver-up out only while another ready source that did
// not give the part up has what it needs, and goes when the part verifies: lag is not shut out for ever
void TstEngineAich::laggingHolderComesBack()
{
    Env env(QStringLiteral("aich-lagging"));
    tune(env);
    env.tuning.requestTimeoutMs = 2000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6502);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig lag, half;
    lag.data = half.data = data;
    lag.pref = half.pref = 1 << 20;
    lag.bytesPerSec = half.bytesPerSec = 32 << 20;
    lag.corrupt = {{5 * B + 1, 5 * B + 2}};
    lag.corruptOnce = true;
    lag.missing = {{P / 2, P}};
    lag.missingStays = true;
    half.avail = {{P / 2, P}};
    half.stallAfterBytes = true;
    half.stallAt = P - P / 2;   // its half once
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://lag"), lag, QStringLiteral("lag"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://half"), half, QStringLiteral("half"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 86.bin"), sz, hashesOf(data, 2), {sl, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 30000);
    auto lagNa = [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://lag")) n += x->notAvailable; return n; };
    const int naAtFailure = lagNa();
    QTRY_VERIFY_WITH_TIMEOUT(lagNa() > naAtFailure, 30000);   // it owned the re-fetch and gave it up (or was refused once more)
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("gaveUpUnits")).toInt(), 1, 30000);   // marked
    changeSource(ed, QStringLiteral("ed2k://lag"), [](SourceConfig &x) { x.missing.clear(); }, true);   // its data came
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("a holder whose map runs ahead of its data comes back", sz, served(ed), dbg);
    QVERIFY(!srcInfo(dbg, QStringLiteral("lag")).banned);
    QVERIFY(srcInfo(dbg, QStringLiteral("lag")).strikes <= 1);   // its transfer error, on proof
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);
    QCOMPARE(dbg.value(QStringLiteral("gaveUpUnits")).toInt(), 0);   // the mark went when the part verified
}

// [aich-617] r3 (d) two sources that both give the part up, and no third. "a" has the whole file, "b" all but block 5
// of part 0; a sends one byte of block 5 wrong once (a transfer error: part 0 fails, no strike, it is isolated). Then their maps lie: a answers
// "not available" for the second half of part 0, b for the first half, both maps still offering the whole part. Each
// one asked for part 0 gives it up (marked, m_gaveUp; with nobody else to fetch it each may be asked again); the part
// waited, as it did before r2 with any source whose map lies ([aich-617] r4: it comes, each refused range asked again in
// halves). What must not happen: a second failure, a strike for b, a ban (the ping-pong costs nothing but time). Once
// their maps tell the truth the part comes if it has not; a has its strike on proof at most, b none, the marks are gone
void TstEngineAich::bothGiveUpNoThird()
{
    Env env(QStringLiteral("aich-both-give-up"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6505);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b;
    a.data = b.data = data;
    a.pref = b.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = 32 << 20;
    a.corrupt = {{5 * B + 1, 5 * B + 2}};
    a.corruptOnce = true;
    b.avail = {{0, 5 * B}, {6 * B, sz}};   // block 5 from a: the failure
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 89.bin"), sz, hashesOf(data, 2), {sa, sb}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 30000);
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &x) { x.missing = {{P / 2, P}}; x.missingStays = true; }, false);
    changeSource(ed, QStringLiteral("ed2k://b"), [](SourceConfig &x) { x.missing = {{0, P / 2}}; x.missingStays = true; x.avail.clear(); }, true);
    auto naOf = [&](const char *uri) { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String(uri)) n += x->notAvailable; return n; };
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 15000) {
        const QVariantMap d = env.engine->debugInfo(id);
        QCOMPARE(d.value(QStringLiteral("unitFailures")).toInt(), 1);
        QVERIFY(srcInfo(d, QStringLiteral("a")).strikes <= 1 && !srcInfo(d, QStringLiteral("a")).banned);
        QCOMPARE(srcInfo(d, QStringLiteral("b")).strikes, 0);
        QVERIFY(env.engine->transfer(id).state != TransferState::Error);
        if (env.engine->transfer(id).state == TransferState::Completed) break;
        QTest::qWait(100);
    }
    qInfo("both give up: \"not available\" answered by a %d, by b %d; parts given up %d", naOf("ed2k://a"), naOf("ed2k://b"),
          env.engine->debugInfo(id).value(QStringLiteral("gaveUpUnits")).toInt());
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &x) { x.missing.clear(); }, true);
    changeSource(ed, QStringLiteral("ed2k://b"), [](SourceConfig &x) { x.missing.clear(); }, true);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("two sources both give the part up", sz, served(ed), dbg);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);
    QVERIFY(!srcInfo(dbg, QStringLiteral("a")).banned && !srcInfo(dbg, QStringLiteral("b")).banned);
    QVERIFY(srcInfo(dbg, QStringLiteral("a")).strikes + srcInfo(dbg, QStringLiteral("b")).strikes <= 1);   // the one wrong block, on proof
    QCOMPARE(dbg.value(QStringLiteral("gaveUpUnits")).toInt(), 0);
}

// [aich-617] r3 a request that times out in the last part, a short one, while that part is isolated: the parts it was
// asked for are marked (m_gaveUp). The walk over them asked for the part at the file's end, which is the last part
// again: a first form of r3 looped there for ever (the suite under load hung in restartKeepsBlackBox). "a" has the
// whole file and sends one byte of the tail wrong once, "b" all but the tail: the tail fails (a alone), isolated. Then
// neither answers for the tail: the requests time out, the part is marked; then both answer and it comes
void TstEngineAich::timeoutInLastPart()
{
    Env env(QStringLiteral("aich-timeout-last"));
    tune(env);
    env.tuning.requestTimeoutMs = 2000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6506);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b;
    a.data = b.data = data;
    a.pref = b.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = 32 << 20;
    a.corrupt = {{P + 100, P + 101}};
    a.corruptOnce = true;
    b.avail = {{0, P}};
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 90.bin"), sz, hashesOf(data, 2), {sa, sb}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 30000);
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &x) { x.stallRanges = {{P, P + 999}}; }, false);
    changeSource(ed, QStringLiteral("ed2k://b"), [](SourceConfig &x) { x.stallRanges = {{P, P + 999}}; x.avail.clear(); }, true);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("gaveUpUnits")).toInt(), 1, 30000);   // a timeout in it
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &x) { x.stallRanges.clear(); }, false);
    changeSource(ed, QStringLiteral("ed2k://b"), [](SourceConfig &x) { x.stallRanges.clear(); }, false);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);
    QCOMPARE(dbg.value(QStringLiteral("gaveUpUnits")).toInt(), 0);
    QCOMPARE(srcInfo(dbg, QStringLiteral("b")).strikes, 0);
}

// [aich-617] r4 F-2: "not available" gives up only the part the refused range lies in. "x" has parts 0 and 1 but not the
// second half of part 1 (by its map), "y" that second half and the tail; x sends one byte of each part wrong once: both
// fail, isolated. x is the only holder of part 0 and owns its re-fetch (x stalls after one block of it: it stays the
// owner); part 1 has no single holder. Then x's map says "all" while the second half of part 1 is still missing (y is
// gone from part 1): x owns part 1 when asked, refuses its second half and gives part 1 up, marked; part 0 stays x's.
// Before r4 every part it owned went (the stalled part 0 marked too, kept from x while y could fetch it)
void TstEngineAich::naGivesUpOnlyTheUnitAsked()
{
    Env env(QStringLiteral("aich-na-one-unit"));
    tune(env);
    env.tuning.requestTimeoutMs = 30000;   // nothing times out in the row
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 6601);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig x, y;
    x.data = y.data = data;
    x.pref = y.pref = 1 << 20;
    x.bytesPerSec = 32 << 20;
    y.bytesPerSec = 2 << 20;   // its share of a re-fetch of part 1 takes seconds: its map changes before
    x.maxPending = 16;
    x.avail = {{0, P + P / 2}};
    x.corrupt = {{5 * B + 1, 5 * B + 2}, {P + 5 * B + 1, P + 5 * B + 2}};
    x.corruptOnce = true;
    x.stallAfterBytes = true;
    x.stallAt = P + P / 2 + B;   // the first copies, then one block
    y.avail = {{P + P / 2, sz}};
    const SearchSource sx = ed->addSource(QStringLiteral("ed2k://x"), x, QStringLiteral("x"));
    const SearchSource sy = ed->addSource(QStringLiteral("ed2k://y"), y, QStringLiteral("y"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 96.bin"), sz, hashesOf(data, 2), {sx, sy}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 2, 60000);
    changeSource(ed, QStringLiteral("ed2k://y"), [](SourceConfig &c) { c.avail = {{2 * P, 2 * P + 999}}; }, true);
    changeSource(ed, QStringLiteral("ed2k://x"), [](SourceConfig &c) { c.avail.clear(); c.missing = {{P + P / 2, 2 * P}}; c.missingStays = true; }, true);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("ownedUnits")).toInt() >= 1, true, 30000);   // part 0: x
    auto naX = [&] { int n = 0; for (const auto &s : ed->stats) if (s->uri == QLatin1String("ed2k://x")) n += s->notAvailable; return n; };
    QTRY_VERIFY_WITH_TIMEOUT(naX() > 0, 30000);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("gaveUpUnits")).toInt(), 1, 10000);   // part 1
    QTest::qWait(300);
    QCOMPARE(env.engine->debugInfo(id).value(QStringLiteral("gaveUpUnits")).toInt(), 1);   // part 0 not marked
    QCOMPARE(env.engine->debugInfo(id).value(QStringLiteral("ownedUnits")).toInt(), 1);    // and still x's
    changeSource(ed, QStringLiteral("ed2k://x"), [](SourceConfig &c) { c.stallAfterBytes = false; c.missing.clear(); }, false);
    changeSource(ed, QStringLiteral("ed2k://y"), [](SourceConfig &c) { c.avail.clear(); }, true);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("not available gives up only its part", sz, served(ed), dbg);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 2);
    QCOMPARE(dbg.value(QStringLiteral("gaveUpUnits")).toInt(), 0);
    QVERIFY(!srcInfo(dbg, QStringLiteral("x")).banned);
}

// [aich-617] r4 F-1: a source that drops the connection when asked for its isolated part gives it up marked (closeSlot),
// and when it is the only holder it fetches the part when it comes back. "holder" has the first half of part 0 (by its
// map) and sends one byte of it wrong once, "other" (slow) the second half and the tail: part 0 fails. Then holder's
// map says "all" and other's only the tail: holder owns the re-fetch and drops at the first request for the second
// half (it always would: failRanges): marked; then it serves it: the part comes from it, nobody banned, the mark gone.
// Row restart: the program stops (cleanly) after the mark and starts again: neither the mark nor the part's isolation
// is saved (as in 6.16: the failures without a verdict are, revA7UnverifiableAcrossRestart), and it ends the same
void TstEngineAich::droppedOnlyHolderComesBack_data()
{
    QTest::addColumn<bool>("restart");
    QTest::newRow("running") << false;
    QTest::newRow("restart") << true;
}

void TstEngineAich::droppedOnlyHolderComesBack()
{
    QFETCH(bool, restart);
    Env env(QStringLiteral("aich-dropped-only-%1").arg(int(restart)));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    env.tuning.sourceRetryBaseMs = 100;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6602);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig h, o;
    h.data = o.data = data;
    h.pref = o.pref = 1 << 20;
    h.bytesPerSec = 32 << 20;
    o.bytesPerSec = 1 << 20;   // its re-fetch of the second half takes seconds: the maps change before
    h.avail = {{0, P / 2}};
    h.corrupt = {{5 * B + 1, 5 * B + 2}};
    h.corruptOnce = true;
    h.failRanges = {{P / 2, P}};   // never asked before its map offers it
    o.avail = {{P / 2, sz}};
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://holder"), h, QStringLiteral("holder"));
    const SearchSource so = ed->addSource(QStringLiteral("ed2k://other"), o, QStringLiteral("other"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 97.bin"), sz, hashesOf(data, 2), {sh, so}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 60000);
    changeSource(ed, QStringLiteral("ed2k://other"), [](SourceConfig &c) { c.avail = {{P, P + 999}}; }, true);
    changeSource(ed, QStringLiteral("ed2k://holder"), [](SourceConfig &c) { c.avail.clear(); }, true);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("gaveUpUnits")).toInt(), 1, 30000);   // dropped: marked
    changeSource(ed, QStringLiteral("ed2k://holder"), [](SourceConfig &c) { c.failRanges.clear(); }, false);
    if (restart) {
        QTest::qWait(300);
        env.engineDown(true);
        env.engineUp();
        const QVariantMap d = env.engine->debugInfo(id);   // as stored: before any source is back
        QCOMPARE(d.value(QStringLiteral("gaveUpUnits")).toInt(), 0);
        QCOMPARE(d.value(QStringLiteral("isolatedUnits")).toInt(), 0);
    }
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("a dropped only holder comes back", sz, served(ed), dbg);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), restart ? 0 : 1);   // (counted per session)
    QVERIFY(!srcInfo(dbg, QStringLiteral("holder")).banned);
    QVERIFY(srcInfo(dbg, QStringLiteral("holder")).strikes <= 1);   // its transfer error, on proof
    QCOMPARE(dbg.value(QStringLiteral("gaveUpUnits")).toInt(), 0);
}

// [aich-617] r4 pausing a download with an isolated part closes every source (closeAllSources): no mark (a close of
// ours), the part's owner let go (r3 kept it, a part stayed with a source that did not come back), and nothing held
// is lost. "holder" sends one byte of part 0 wrong once (part 0 fails, isolated) and does not come back after the
// pause (it drops at every request); "other" has the whole file: the download ends from it
void TstEngineAich::pauseResumeKeepsIsolated()
{
    Env env(QStringLiteral("aich-pause-isolated"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 6603);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig h, o;
    h.data = o.data = data;
    h.pref = o.pref = 1 << 20;
    h.bytesPerSec = 32 << 20;
    o.bytesPerSec = 4 << 20;
    h.corrupt = {{5 * B + 1, 5 * B + 2}};
    h.corruptOnce = true;
    h.avail = {{0, P}};
    o.avail = {{P, sz}};   // part 0 from holder alone: the failure is its own
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://holder"), h, QStringLiteral("holder"));
    const SearchSource so = ed->addSource(QStringLiteral("ed2k://other"), o, QStringLiteral("other"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 98.bin"), sz, hashesOf(data, 2), {sh, so}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 30000);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("ownedUnits")).toInt() == 1, 30000);   // holder's re-fetch
    env.engine->pause(id);
    const QVariantMap paused = env.engine->debugInfo(id);
    QCOMPARE(paused.value(QStringLiteral("gaveUpUnits")).toInt(), 0);   // a close of ours marks nothing
    QCOMPARE(paused.value(QStringLiteral("ownedUnits")).toInt(), 0);    // and lets the part go
    const qint64 held = env.info(id).done;
    changeSource(ed, QStringLiteral("ed2k://holder"), [](SourceConfig &c) { c.failRanges = {{0, 3 * P + 999}}; }, false);
    changeSource(ed, QStringLiteral("ed2k://other"), [](SourceConfig &c) { c.avail.clear(); }, false);
    QTest::qWait(500);
    env.engine->resume(id);
    QVERIFY(env.info(id).done >= held);   // nothing held is lost
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("pause and resume with an isolated part", sz, served(ed), dbg);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);
    QCOMPARE(srcInfo(dbg, QStringLiteral("other")).strikes, 0);
}

// [aich-617] r4 F-3 with three sources whose maps all say "the whole file": "a" lacks the second half of part 0, "b" the
// first half, "c" the middle half; only a and b together hold every byte. The download ends, nobody struck
void TstEngineAich::oppositeLiesThreeSources()
{
    Env env(QStringLiteral("aich-opposite-three"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 6604);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b, c;
    a.data = b.data = c.data = data;
    a.pref = b.pref = c.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = c.bytesPerSec = 32 << 20;
    a.missing = {{P / 2, P}};
    b.missing = {{0, P / 2}};
    c.missing = {{P / 4, 3 * P / 4}};
    a.missingStays = b.missingStays = c.missingStays = true;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    const SearchSource sc = ed->addSource(QStringLiteral("ed2k://c"), c, QStringLiteral("c"));
    env.engineUp();
    QElapsedTimer clock;
    clock.start();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 99.bin"), sz, hashesOf(data, 2), {sa, sb, sc}));
    const bool done = env.waitDone(id, 20000);   // [aich-617] r5 measured 0.7-6.1 s (8 runs each, Linux and ASan side by side): 3 x the worst
    qInfo("three sources: done %d in %lld ms", int(done), clock.elapsed());   // [aich-617] r5
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("three sources, two of them cover the part", sz, served(ed), dbg);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 0);
    for (const char *k : {"a", "b", "c"}) QCOMPARE(srcInfo(dbg, QLatin1String(k)).strikes, 0);
}

// [aich-617] r4 F-3: a source that refuses everything it is asked (its map says "all", it has nothing) alone, for 60 s:
// it is asked no more often than before r4 (each refusal pauses it as before; only the next request is smaller). At
// 166f6e88 it was asked 12 times in the 60 s (twice), as with r4; the bound here is that and 2 (the timer's grain)
void TstEngineAich::refuserNotAskedInAStorm()
{
    Env env(QStringLiteral("aich-refuser-storm"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 6605);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig n;
    n.data = data;
    n.pref = 1 << 20;
    n.missing = {{0, sz}};
    n.missingStays = true;
    const SearchSource sn = ed->addSource(QStringLiteral("ed2k://nothing"), n, QStringLiteral("nothing"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 100.bin"), sz, hashesOf(data, 2), {sn}));
    QTRY_VERIFY_WITH_TIMEOUT(ed->source(QStringLiteral("ed2k://nothing")) && !ed->source(QStringLiteral("ed2k://nothing"))->requests.isEmpty(), 30000);
    QTest::qWait(60000);
    int asks = 0;
    for (const auto &s : ed->stats) if (s->uri == QLatin1String("ed2k://nothing")) asks += int(s->requests.size());
    qInfo("refuser: asked %d times in 60 s; requests cut to a half %d", asks, env.engine->debugInfo(id).value(QStringLiteral("naSplitRequests")).toInt());
    QVERIFY2(asks <= 12 + 2, "a source that refuses everything was asked more often than before");
    QCOMPARE(env.info(id).done, 0);
}

// [aich-617] r4 F-3: what a source refused is forgotten when its map changes. "a" says "all" and lacks 100 bytes in
// the middle of part 0 until its map changes; "b" offers only the tail at first. a reaches the edge of what it has and refuses a
// byte there; then b offers the second half of part 0 too (and so those bytes) and sends nothing (nothing times out in the row): a's refused
// byte is left out while b offers it. Then a's map changes and it has everything: asked again at once, also in the end
// game for what b holds and does not send: the download ends long before b's requests time out
void TstEngineAich::refuserAskedAgainAfterMapChange()
{
    Env env(QStringLiteral("aich-refuser-map"));
    tune(env);
    env.tuning.requestTimeoutMs = 60000;
    env.tuning.naKeepMs = 0;   // [aich-617] r5 the map change forgets at once (by default not within 30 s: announcerKeepsNobodyOut)
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6606);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b;
    a.data = b.data = data;
    a.pref = b.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = 32 << 20;
    a.missing = {{P / 2, P / 2 + 100}};   // 100 bytes
    a.missingStays = true;
    b.avail = {{P, sz}};
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 101.bin"), sz, hashesOf(data, 2), {sa, sb}));
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("a")).naRefused > 0, 60000);
    changeSource(ed, QStringLiteral("ed2k://b"), [sz](SourceConfig &c) { c.avail = {{P / 2, sz}}; c.stallAfterBytes = true; c.stallAt = 0; }, true);
    QTest::qWait(500);
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &c) { c.missing.clear(); }, true);
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    report("what a source refused is forgotten when its map changes", sz, served(ed), env.engine->debugInfo(id));
}

// [aich-617] r4 F-3: the refused set never keeps the only holder out for good. A refused byte is left out of a
// source's candidates only while another ready source offers it and has not refused it too; when no such source is
// left, it is asked again after its pause (as before r4). "a" lacks 100 bytes in the middle of part 0 for a while (its
// map says "all", its answers "not available") and refuses a byte there; then "b" offers that half and sends nothing, then
// drops at every request (it is closed and comes back later and later). a gets its data (its map does not change): it
// is asked again while b is away
void TstEngineAich::refusedOnlyHolderAskedAgain()
{
    Env env(QStringLiteral("aich-refused-only"));
    tune(env);
    env.tuning.requestTimeoutMs = 60000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6607);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b;
    a.data = b.data = data;
    a.pref = b.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = 32 << 20;
    a.missing = {{P / 2, P / 2 + 100}};   // 100 bytes
    a.missingStays = true;
    b.avail = {{P, sz}};
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 102.bin"), sz, hashesOf(data, 2), {sa, sb}));
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("a")).naRefused > 0, 60000);
    changeSource(ed, QStringLiteral("ed2k://b"), [sz](SourceConfig &c) { c.avail = {{P / 2, sz}}; c.stallAfterBytes = true; c.stallAt = 0; }, true);
    QTest::qWait(500);
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &c) { c.missing.clear(); }, false);   // its data, no new map
    changeSource(ed, QStringLiteral("ed2k://b"), [sz](SourceConfig &c) { c.failRanges = {{0, sz}}; }, false);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    report("the refused set never keeps the only holder out", sz, served(ed), env.engine->debugInfo(id));
}

// [aich-617] r4 F-3: a refused byte is not asked again while another source offers it. "a" has the whole file but 4
// bytes in the middle of part 0 (its map says "all"); "b" offers the whole file and sends nothing (nothing times out
// in the row). a refuses the 4 bytes once each (with the halving that finds them) and then is not asked them again:
// its "not available" answers stop (each one asked again would be one more every pause of at most 10 s). Then b sends
void TstEngineAich::refusedByteNotAskedAgain()
{
    Env env(QStringLiteral("aich-refused-byte"));
    tune(env);
    env.tuning.requestTimeoutMs = 300000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6611);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b;
    a.data = b.data = data;
    a.pref = b.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = 32 << 20;
    a.missing = {{P / 2, P / 2 + 4}};
    a.missingStays = true;
    b.stallAfterBytes = true;
    b.stallAt = 0;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 106.bin"), sz, hashesOf(data, 2), {sa, sb}));
    auto naA = [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://a")) n += x->notAvailable; return n; };
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("a")).naRefused > 0, 60000);
    QTest::qWait(20000);   // the 4 bytes found (each refusal pauses a: 250 ms, doubled, at most 10 s)
    const int n1 = naA();
    QTest::qWait(25000);
    const int n2 = naA();
    qInfo("refused byte: \"not available\" from a %d, %d after 25 s more", n1, n2);
    QCOMPARE(n2, n1);
    changeSource(ed, QStringLiteral("ed2k://b"), [](SourceConfig &c) { c.stallAfterBytes = false; }, false);   // b sends
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    report("a refused byte is not asked again", sz, served(ed), env.engine->debugInfo(id));
}

// [aich-617] r4 F-3: sources that never refuse (eD2k never says "not available"; a web source here too) are asked as
// before: no request cut to a half, nothing refused
void TstEngineAich::mixedNetworksNoSplit()
{
    Env env(QStringLiteral("aich-mixed-nosplit"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * P + 4321, 6608);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig e, w;
    e.data = w.data = data;
    e.pref = w.pref = 1 << 20;
    e.bytesPerSec = w.bytesPerSec = 16 << 20;
    e.corrupt = {{P + 5 * B + 1, P + 5 * B + 2}};
    e.corruptOnce = true;   // a failure and a re-fetch too
    const SearchSource se = ed->addSource(QStringLiteral("ed2k://emule"), e, QStringLiteral("emule"));
    const SearchSource sw = http->addSource(QStringLiteral("http://web/g"), w);
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 103.bin"), sz, hashesOf(data, 2), {se, sw}));
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("sources that never refuse", sz, served(ed) + served(http), dbg);
    QCOMPARE(dbg.value(QStringLiteral("naSplitRequests")).toInt(), 0);
    QCOMPARE(srcInfo(dbg, QStringLiteral("emule")).naRefused, 0);
    for (const auto &s : ed->stats) for (const auto &r : s->requests) QVERIFY(r.second == (1 << 20) || r.first + r.second == sz || r.second < (1 << 20));
}

// [aich-617] r4 (reviewer's gap holderIgnoresTrust): a source that lacks part of an isolated part is kept out of it only
// while a TRUSTED ready source holds what it needs. "a" (eD2k) has the first half of part 0 and sends one byte of it
// wrong once, "b" (eD2k) the second half: part 0 fails, isolated. "gnut", a Gnutella copy found by name (a candidate,
// not trusted), offers the whole file and sends nothing; it takes one request at a time and holds it in the last part,
// which nobody else has yet, so it has no room for part 0 (it never ends: no slow replacement, no timeout in the row).
// a and b fetch part 0 again: verified. Counted as a holder, the candidate kept them out and part 0 never came. Then a
// gets the last part too and the file ends
void TstEngineAich::untrustedHolderKeepsNobodyOut()
{
    Env env(QStringLiteral("aich-untrusted-holder"));
    tune(env);
    env.tuning.requestTimeoutMs = 300000;
    env.tuning.slowForMs = 300000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(2 * P + 999, 6609);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b, c;
    a.data = b.data = c.data = data;
    a.pref = b.pref = c.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = c.bytesPerSec = 32 << 20;
    a.avail = {{0, P / 2}, {P, 2 * P}};
    a.corrupt = {{5 * B + 1, 5 * B + 2}};
    a.corruptOnce = true;
    b.avail = {{P / 2, 2 * P}};
    a.stallAfterBytes = b.stallAfterBytes = c.stallAfterBytes = true;   // a and b wait until the candidate holds its request
    a.stallAt = b.stallAt = c.stallAt = 0;
    c.avail = {{2 * P, sz}};   // the last part first: its one request goes there
    c.maxPending = 1;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    const QString gu = QStringLiteral("gnut://9.0.0.2/ep104.bin");
    SearchSource sc = gn->addSource(gu, c, QStringLiteral("gnut"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), hashesOf(data, 1).toVariant());
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 104.bin"), sz, hashesOf(data, 2), {sa, sb, sc}));
    QTRY_VERIFY_WITH_TIMEOUT(gn->source(gu) != nullptr && !gn->source(gu)->requests.isEmpty(), 30000);
    QCOMPARE(gn->source(gu)->requests.size(), 1);
    QVERIFY(gn->source(gu)->requests.first().first >= 2 * P);
    changeSource(gn, gu, [](SourceConfig &x) { x.avail.clear(); }, true);   // now it holds the whole file
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &x) { x.stallAfterBytes = false; }, false);
    changeSource(ed, QStringLiteral("ed2k://b"), [](SourceConfig &x) { x.stallAfterBytes = false; }, false);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 30000);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("verified")).toLongLong() == 2 * P, 30000);
    QCOMPARE(gn->source(gu)->requests.size(), 1);   // it never had room for part 0
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &x) { x.avail.clear(); }, true);
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("an untrusted holder keeps nobody out", sz, served(ed) + served(gn), dbg);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);
    QCOMPARE(served(gn), 0);
}

// [aich-617] r3 L-r2-b: a sender judged on more than one part's worth of black-box entries. "liar" holds block 5 of
// part 0 alone and sends it wrong twice (then nothing), "honest" the rest of part 0 (then, after the second failure,
// everything). The part fails twice; the black box holds 2 x 9 728 000 bytes of entries. Once it verifies, both of
// liar's entries are read: 2 bad blocks, nothing right: banned by share. Read capped at one part's worth, the second
// entry is not read: one bad block, a strike
void TstEngineAich::twoFailuresBanByShare()
{
    Env env(QStringLiteral("aich-twofail-share"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 6503);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig liar, honest;
    liar.data = honest.data = data;
    liar.pref = honest.pref = 1 << 20;
    liar.bytesPerSec = honest.bytesPerSec = 32 << 20;
    liar.avail = {{5 * B, 6 * B}};
    liar.corrupt = {{5 * B + 3, 5 * B + 4}};   // always
    liar.stallAfterBytes = true;
    liar.stallAt = 2 * B;
    honest.avail = {{0, 5 * B}, {6 * B, sz}};
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://liar"), liar, QStringLiteral("liar"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), honest, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 87.bin"), sz, hashesOf(data, 2), {sl, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 2, 30000);
    changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &x) { x.avail.clear(); }, true);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("liar")).banned
                                 || srcInfo(env.engine->debugInfo(id), QStringLiteral("liar")).strikes > 0, 10000);   // the verdict
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("two failures, one sender's two bad blocks", sz, served(ed), dbg);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 2);
    QVERIFY2(srcInfo(dbg, QStringLiteral("liar")).banned, "the second failure's entry was not read: one bad block, no ban");
    QCOMPARE(srcInfo(dbg, QStringLiteral("honest")).strikes, 0);
}

// [aich-617] r3 L-r2-c: forgiveness takes back what the part's failures gave, not more. "honest" sends one byte of part 1
// wrong once (proven at its verify: a strike that stays) and shares part 0 with "liar" (its first half, one byte wrong
// every time, four times, then nothing): failures 1 to 3 of part 0 strike nobody, the 4th strikes both. Part 0 waits
// for its first half (only liar has it, and it stalls) until honest has everything; liar's requests time out (it is
// kept out of part 0 then: with fewer strikes than honest it was "the better track record" and held part 0 for ever,
// m_gaveUp), part 0 verifies: honest is found right and loses the one strike part 0 gave: 1 left, not 0
void TstEngineAich::forgivenOnlyWhatWasCounted()
{
    Env env(QStringLiteral("aich-forgive-counted"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 6504);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig liar, honest;
    liar.data = honest.data = data;
    liar.pref = honest.pref = 1 << 20;
    liar.bytesPerSec = honest.bytesPerSec = 32 << 20;
    liar.avail = {{0, P / 2}};
    liar.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    liar.stallAfterBytes = true;
    liar.stallAt = 4 * (P / 2);
    honest.avail = {{P / 2, sz}};
    honest.corrupt = {{P + 3 * B + 9, P + 3 * B + 10}};
    honest.corruptOnce = true;
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://liar"), liar, QStringLiteral("liar"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), honest, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 88.bin"), sz, hashesOf(data, 2), {sl, sh}));
    // part 0 failed 4 times, part 1 once and verified (its strike on proof): honest has 2 strikes
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 5
                                 && srcInfo(env.engine->debugInfo(id), QStringLiteral("honest")).strikes == 2, 60000);
    QCOMPARE(srcInfo(env.engine->debugInfo(id), QStringLiteral("liar")).strikes, 1);
    changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &x) { x.avail.clear(); }, true);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("honest")).strikes < 2, 10000);   // the verdict
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("forgiven what the part gave", sz, served(ed), dbg);
    QCOMPARE(srcInfo(dbg, QStringLiteral("honest")).strikes, 1);
    QVERIFY(!srcInfo(dbg, QStringLiteral("honest")).banned);
}

// [rev-aich-617 r3] reviewer: R2-1 again, the part given up by dropping the connection instead of "not available" or a
// timeout. "poison" says it has the whole file, sends block 5 of part 0 wrong every time and drops the connection when
// asked for the second half of part 0 (it is opened again: sourceRetryBaseMs); "honest" has everything. closeSlot gives
// the isolated part up without the mark of r3 (giveUpUnits): if poison owns each re-fetch again once it is back, every
// attempt is shared with honest, and after kFailsNoVerdict failures both are struck. Asserted as for R2-1: honest is
// never banned (and never struck, no root), the download ends right
void TstEngineAich::revR3ShedByDisconnect_data()
{
    QTest::addColumn<bool>("withRoot");
    QTest::newRow("noRoot") << false;
    QTest::newRow("root") << true;
}

void TstEngineAich::revR3ShedByDisconnect()
{
    QFETCH(bool, withRoot);
    Env env(QStringLiteral("rev7r3-drop-%1").arg(int(withRoot)));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    env.tuning.sourceRetryBaseMs = 100;   // back well before honest has sent the second half
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7301);
    const qint64 sz = data.size();
    const AichTree t = aichOf(data);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig po, ho;
    po.data = ho.data = data;
    po.pref = ho.pref = 1 << 20;
    po.bytesPerSec = 32 << 20;
    ho.bytesPerSec = 2 << 20;   // poison has the more verified bytes: "the better track record" ([engine-3])
    po.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    po.failRanges = {{P / 2, P}};
    if (withRoot) {
        po.aichRoot = ho.aichRoot = t.root;
        po.aichAnswer = ho.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    }
    const SearchSource sp = ed->addSource(QStringLiteral("ed2k://poison"), po, QStringLiteral("poison"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    if (withRoot) h.aich = t.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 91.bin"), sz, h, {sp, sh}));
    int honestBanAt = -1, poisonBanAt = -1, honestMost = 0;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 90000 && env.engine->transfer(id).state != TransferState::Completed) {
        const QVariantMap d = env.engine->debugInfo(id);
        const int f = d.value(QStringLiteral("unitFailures")).toInt();
        honestMost = qMax(honestMost, srcInfo(d, QStringLiteral("honest")).strikes);
        if (honestBanAt < 0 && srcInfo(d, QStringLiteral("honest")).banned) honestBanAt = f;
        if (poisonBanAt < 0 && srcInfo(d, QStringLiteral("poison")).banned) poisonBanAt = f;
        if (honestBanAt >= 0) break;
        QTest::qWait(50);
    }
    const bool done = env.waitDone(id, 500);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report(qPrintable(QStringLiteral("rev r3 poisoner drops the connection (root %1)").arg(int(withRoot))), sz, served(ed), dbg);
    qInfo("rev r3 drop (root %d): done %d; unit failures %d; poison banned at %d, honest banned at %d (most strikes %d); status %s", int(withRoot),
          int(done), dbg.value(QStringLiteral("unitFailures")).toInt(), poisonBanAt, honestBanAt, honestMost, qPrintable(env.info(id).statusText));
    QVERIFY2(dbg.value(QStringLiteral("unitFailures")).toInt() >= 1, "the row did not reach its case: part 0 never failed");
    // [aich-617] r4 fixed: a source that drops the connection gives its isolated part up marked (closeSlot)
    QVERIFY2(honestBanAt < 0, "the honest source was banned: a poisoner that drops the connection in the isolated part shares every re-fetch");
    QCOMPARE(honestMost, 0);
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [rev-aich-617 r3] reviewer: the mark must not stall a download. "holder" has the whole file and sends one byte of
// block 5 of part 0 wrong once (part 0 fails, isolated, no strike); "liar" says it has the whole file but answers "not
// available" for all of part 0, for ever. Then holder stops answering for part 0: its request times out and it is
// marked (m_gaveUp); liar, unmarked, has "what the part needs" by its map, which lies. The way out is liar's own give-up
// (it owns the part when asked: not available, marked): both marked, neither kept out. Holder answers again; the
// download must end right, nobody banned, part 0 failed once
void TstEngineAich::revR3MarkedOnlyHolderEnds()
{
    Env env(QStringLiteral("rev7r3-onlyholder"));
    tune(env);
    env.tuning.requestTimeoutMs = 2000;
    env.tuning.sourceRetryBaseMs = 300;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 7302);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig ho, li;
    ho.data = li.data = data;
    ho.pref = li.pref = 1 << 20;
    ho.bytesPerSec = li.bytesPerSec = 32 << 20;
    ho.corrupt = {{5 * B + 1, 5 * B + 2}};
    ho.corruptOnce = true;
    li.missing = {{0, P}};
    li.missingStays = true;
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://holder"), ho, QStringLiteral("holder"));
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://liar"), li, QStringLiteral("liar"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 92.bin"), sz, hashesOf(data, 2), {sh, sl}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 30000);
    changeSource(ed, QStringLiteral("ed2k://holder"), [](SourceConfig &x) { x.stallRanges = {{0, P}}; }, false);
    auto cancels = [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://holder")) n += x->cancelCount; return n; };
    const int c0 = cancels();
    QTRY_VERIFY_WITH_TIMEOUT(cancels() > c0 && env.engine->debugInfo(id).value(QStringLiteral("gaveUpUnits")).toInt() == 1, 30000);   // timed out: marked
    changeSource(ed, QStringLiteral("ed2k://holder"), [](SourceConfig &x) { x.stallRanges.clear(); }, false);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev r3 the marked source is the only real holder", sz, served(ed), dbg);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);
    QVERIFY(!srcInfo(dbg, QStringLiteral("holder")).banned && !srcInfo(dbg, QStringLiteral("liar")).banned);
    QVERIFY(srcInfo(dbg, QStringLiteral("holder")).strikes <= 1);   // its transfer error, on proof
    QCOMPARE(srcInfo(dbg, QStringLiteral("liar")).strikes, 0);
    QCOMPARE(dbg.value(QStringLiteral("gaveUpUnits")).toInt(), 0);
}

// [rev-aich-617 r3] reviewer: the author's named limit (2), older than the round, on record. Two honest sources whose
// maps both say "the whole file" while each lacks one half of part 0: "a" answers "not available" for the second half,
// "b" for the first, for ever (missingStays); no failure, no AICH involved. Between them they hold every byte. Must the
// download end? It should: each half has a source that sends it. At 166f6e88 it stops 1 MiB short: the last free run
// is a 1 MiB request across the middle of part 0 (4194304 + 1048576; the middle is 4864000), each source lacks a piece
// of it, and both are asked that same request again and again (10 s pauses), never a smaller one. Two one-line fixes
// tried and not enough: leaving out the range a paused source refused last (the rest of the run is in it), and halving
// the request while paused (rarest-first gives both the same offset: it stopped at a quarter of the file)
void TstEngineAich::revR3OppositeLiesBeforeFailure()
{
    Env env(QStringLiteral("rev7r3-opposite"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 7303);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b;
    a.data = b.data = data;
    a.pref = b.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = 32 << 20;
    a.missing = {{P / 2, P}};
    b.missing = {{0, P / 2}};
    a.missingStays = b.missingStays = true;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    env.engineUp();
    QElapsedTimer clock;
    clock.start();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 93.bin"), sz, hashesOf(data, 2), {sa, sb}));
    // [rev-aich-617 r4] 25-45 s mostly, 90 s and 148 s seen at c2810121
    const bool done = env.waitDone(id, 20000);   // [aich-617] r5 measured 0.7-6.1 s (8 runs each, Linux and ASan side by side): 3 x the worst
    qInfo("rev r3 opposite: done %d in %lld ms", int(done), clock.elapsed());   // [aich-617] r5
    const QVariantMap dbg = env.engine->debugInfo(id);
    auto naOf = [&](const char *uri) { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String(uri)) n += x->notAvailable; return n; };
    report("rev r3 opposite lying maps before any failure", sz, served(ed), dbg);
    qInfo("rev r3 opposite: done %d; \"not available\" a %d, b %d; unit failures %d; status %s", int(done), naOf("ed2k://a"), naOf("ed2k://b"),
          dbg.value(QStringLiteral("unitFailures")).toInt(), qPrintable(env.info(id).statusText));
    for (const auto &x : ed->stats) {   // what each was asked last
        QStringList last;
        for (int k = qMax(0, int(x->requests.size()) - 6); k < x->requests.size(); ++k)
            last << QStringLiteral("%1+%2").arg(x->requests.at(k).first).arg(x->requests.at(k).second);
        qInfo("rev r3 opposite: %s asked last %s", qPrintable(x->uri), qPrintable(last.join(QLatin1Char(' '))));
    }
    qInfo("rev r3 opposite: verified %s", qPrintable(QVariant(dbg.value(QStringLiteral("verifiedRanges"))).toString()));
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 0);
    QVERIFY(!srcInfo(dbg, QStringLiteral("a")).banned && !srcInfo(dbg, QStringLiteral("b")).banned);
    // [aich-617] r4 fixed: a refused range is asked again in halves, a refused byte left out while the other offers it
    QVERIFY2(done, "two sources that each lack one half (their maps say the whole) and hold all between them: never completes");
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [rev-aich-617 r3] reviewer: the timeout walk of r3 (checkTimeouts) at the edges timeoutInLastPart leaves: a file
// whose size is an exact multiple of the part (unitAt(size) is an empty unit at the end) and a file of one short part.
// "a" has the whole file and sends one byte of the last part wrong once (it fails, isolated); "b" (when there is more
// than one part) the rest. Then neither answers for the last part: the requests time out, the part is marked; then
// both answer and it comes. Must end (no hang of the walk), the mark goes at verify
void TstEngineAich::revR3TimeoutWalkEdges_data()
{
    QTest::addColumn<qint64>("size");
    QTest::newRow("exactMultiple") << qint64(2 * P);
    QTest::newRow("onePart") << qint64(P / 3);
}

void TstEngineAich::revR3TimeoutWalkEdges()
{
    QFETCH(qint64, size);
    Env env(QStringLiteral("rev7r3-walk-%1").arg(size));
    tune(env);
    env.tuning.requestTimeoutMs = 2000;
    env.tuning.sourceRetryBaseMs = 300;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(size, 7304);
    const qint64 sz = data.size();
    const qint64 last = ((sz - 1) / P) * P;
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b;
    a.data = b.data = data;
    a.pref = b.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = 32 << 20;
    a.corrupt = {{last + 100, last + 101}};
    a.corruptOnce = true;
    b.avail = {{0, last}};
    QList<SearchSource> srcs{ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"))};
    if (last > 0) srcs << ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 94.bin"), sz, hashesOf(data, 2), srcs));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 30000);
    changeSource(ed, QStringLiteral("ed2k://a"), [last, sz](SourceConfig &x) { x.stallRanges = {{last, sz}}; }, false);
    if (last > 0) changeSource(ed, QStringLiteral("ed2k://b"), [last, sz](SourceConfig &x) { x.stallRanges = {{last, sz}}; x.avail.clear(); }, true);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("gaveUpUnits")).toInt(), 1, 30000);   // a timeout in it
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &x) { x.stallRanges.clear(); }, false);
    if (last > 0) changeSource(ed, QStringLiteral("ed2k://b"), [](SourceConfig &x) { x.stallRanges.clear(); }, false);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 1);
    QCOMPARE(dbg.value(QStringLiteral("gaveUpUnits")).toInt(), 0);
    if (last > 0) QCOMPARE(srcInfo(dbg, QStringLiteral("b")).strikes, 0);
}

// [rev-aich-617 r3] reviewer: colludersGiveUpInTurn with more givers, which coordinate. Each giver (says it has the whole
// file, sends block 5 of part 0 wrong every time, answers "not available" for the second half of part 0) is kept out
// only after its own give-up (m_gaveUp is per source), and [engine-3] lets a source that sent nothing of the failed copy
// in first: a fresh giver that offers part 0 right at a failure could own each re-fetch in turn, one shared failure
// each, and from failure kFailsNoVerdict + 1 (4) every failure strikes all its senders, honest included. Here giver i
// offers part 0 only once part 0 failed i times (the test plays the attacker; the givers have the other parts, honest
// part 0 alone and comes 1.5 s late). As constructed honest re-fetches the part alone before the next giver is in
// (one failure): the race is not won this way; the row guards the outcome. Asserted: honest is never banned, the
// download ends right
void TstEngineAich::revR3SybilGiversInTurn_data()
{
    QTest::addColumn<int>("givers");
    QTest::newRow("three") << 3;
    QTest::newRow("five") << 5;
}

void TstEngineAich::revR3SybilGiversInTurn()
{
    QFETCH(int, givers);
    Env env(QStringLiteral("rev7r3-sybil-%1").arg(givers));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    // the givers fetch the other parts (verified bytes: each is "the better track record" than honest, [engine-3]);
    // honest has part 0 alone
    const QByteArray data = randomBytes(8 * P + 999, 7305);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig g, ho;
    g.data = ho.data = data;
    g.pref = ho.pref = 1 << 20;
    g.bytesPerSec = 32 << 20;
    ho.bytesPerSec = 8 << 20;
    ho.avail = {{0, P}};
    ho.queuedMs = 1500;   // the givers write the first half of part 0 first
    g.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    g.missing = {{P / 2, P}};
    g.missingStays = true;
    QList<SearchSource> srcs;
    for (int i = 0; i < givers; ++i) {
        SourceConfig gi = g;
        if (i > 0) gi.avail = {{P, sz}};   // the attacker's coordination: giver i offers part 0 once part 0 failed i times
        srcs << ed->addSource(QStringLiteral("ed2k://giver%1").arg(i), gi, QStringLiteral("giver%1").arg(i));
    }
    srcs << ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 95.bin"), sz, hashesOf(data, 2), srcs));
    int honestMost = 0, honestBanAt = -1;
    QElapsedTimer clock;
    clock.start();
    int offered = 1;
    while (clock.elapsed() < 120000 && env.engine->transfer(id).state != TransferState::Completed) {
        const QVariantMap d = env.engine->debugInfo(id);
        const int f = d.value(QStringLiteral("unitFailures")).toInt();
        while (offered < givers && offered <= f) {   // a fresh giver, not among the senders of a failed copy
            changeSource(ed, QStringLiteral("ed2k://giver%1").arg(offered), [](SourceConfig &x) { x.avail.clear(); }, true);
            ++offered;
        }
        honestMost = qMax(honestMost, srcInfo(d, QStringLiteral("honest")).strikes);
        if (srcInfo(d, QStringLiteral("honest")).banned) { honestBanAt = d.value(QStringLiteral("unitFailures")).toInt(); break; }
        QTest::qWait(50);
    }
    const bool done = env.waitDone(id, 500);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report(qPrintable(QStringLiteral("rev r3 %1 givers in turn").arg(givers)), sz, served(ed), dbg);
    int giversBanned = 0;
    for (int i = 0; i < givers; ++i) giversBanned += srcInfo(dbg, QStringLiteral("giver%1").arg(i)).banned ? 1 : 0;
    qInfo("rev r3 sybil (%d givers): done %d; unit failures %d; honest most strikes %d, banned at %d; givers banned %d; status %s", givers, int(done),
          dbg.value(QStringLiteral("unitFailures")).toInt(), honestMost, honestBanAt, giversBanned, qPrintable(env.info(id).statusText));
    QVERIFY2(honestBanAt < 0, "the honest source was banned: givers that each give the part up once, in turn, share every re-fetch with it");
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [rev-aich-617 r4] reviewer: a mark for a source that did nothing wrong, followed to where it costs a strike. "honest"
// has the whole file and sends only right bytes, but once stops answering for part 0 (a slow line: its request times
// out, it is marked, m_gaveUp; an ed3k source sent to a remote queue gives its requests back "not available" and is
// marked the same way). "poison" (R2-1) says it has the whole file, sends block 5 of part 0 wrong every time and answers
// "not available" for the second half: marked at its first give-up. Both marked, neither is kept out: each attempt is
// shared again (poison, the better track record, owns it, gives the second half up, honest fills it), and from failure
// kFailsNoVerdict + 1 every failure strikes both. Asserted: honest is never banned, the download ends right
int gaveUpCount(const QVariantMap &dbg, qint64 unit, const QString &needle);   // [rev-aich-617 r5] defined below

void TstEngineAich::revR4HonestMarkedThenGiver()
{
    Env env(QStringLiteral("rev7r4-marked-giver"));
    tune(env);
    env.tuning.requestTimeoutMs = 2000;
    env.tuning.sourceRetryBaseMs = 100;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7401);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig po, ho;
    po.data = ho.data = data;
    po.pref = ho.pref = 1 << 20;
    po.bytesPerSec = 32 << 20;
    ho.bytesPerSec = 1 << 20;   // [aich-617] r5 (was 4 MiB/s: with r5 honest fetches part 0 again alone at once, done before its slow moment was set)
    po.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    po.missing = {{P / 2, P}};
    po.missingStays = true;
    const SearchSource sp = ed->addSource(QStringLiteral("ed2k://poison"), po, QStringLiteral("poison"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 96.bin"), sz, hashesOf(data, 2), {sp, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 1, 30000);
    // honest's slow moment, in part 0 (poison is marked at its give-up, if not already)
    changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &x) { x.stallRanges = {{0, P}}; }, false);
    auto cancels = [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://honest")) n += x->cancelCount; return n; };
    const int c0 = cancels();
    QTRY_VERIFY_WITH_TIMEOUT(cancels() > c0, 30000);   // timed out in part 0: marked
    // [rev-aich-617 r5] reviewer: the row is about an honest source that WAS marked: say so (the count goes at verify)
    qInfo("rev r4 marked giver: honest gave part 0 up %d times after its slow moment", gaveUpCount(env.engine->debugInfo(id), 0, QStringLiteral("honest")));
    changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &x) { x.stallRanges.clear(); }, false);
    int honestBanAt = -1, honestMost = 0;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 90000 && env.engine->transfer(id).state != TransferState::Completed) {
        const QVariantMap d = env.engine->debugInfo(id);
        honestMost = qMax(honestMost, srcInfo(d, QStringLiteral("honest")).strikes);
        if (srcInfo(d, QStringLiteral("honest")).banned) { honestBanAt = d.value(QStringLiteral("unitFailures")).toInt(); break; }
        QTest::qWait(50);
    }
    const bool done = env.waitDone(id, 500);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev r4 honest marked, then the giver", sz, served(ed), dbg);
    qInfo("rev r4 marked giver: done %d; unit failures %d; honest most strikes %d, banned at %d; poison banned %d strikes %d; status %s", int(done),
          dbg.value(QStringLiteral("unitFailures")).toInt(), honestMost, honestBanAt, int(srcInfo(dbg, QStringLiteral("poison")).banned),
          srcInfo(dbg, QStringLiteral("poison")).strikes, qPrintable(env.info(id).statusText));
    // [rev-aich-617 r4] reviewer: open at c2810121 (and at 9a99917f: a timeout marks since r3); remove with the fix. At
    // c2810121 the honest source had 2 strikes or more in 9 runs of 9 (banned in 4, once with the download in error,
    // "File Mismatch", both sources banned); with a fix that keeps out the source that gave the part up more often, 0
    // [aich-617] r5 fixed: of two that gave the part up the one that did so more often is kept out, and a source that
    // refused a piece of it is no whole holder
    QVERIFY2(honestMost == 0, qPrintable(QStringLiteral("the honest source was struck %1 times (banned at failure %2): marked once for a slow moment, it shares every re-fetch with the giver").arg(honestMost).arg(honestBanAt)));
    QVERIFY(honestBanAt < 0);
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [rev-aich-617 r4] reviewer, a measurement (question 2a/2b): what refusers cost in requests. Three "refusers" say they
// have the whole file and answer "not available" for every request, for ever; "nibbler" sends one byte of each request
// and then answers "not available" (data resets its pause: [ed3k2-604]); "honest" has everything, slowly. Over 120 s
// the requests each received are counted (printed: compare builds). Asserted only what must hold whatever the build:
// a refuser is asked at most once per pause after the first few (10 s at most: 12 a minute is far above), the honest
// source keeps being asked, the file is right
void TstEngineAich::revR4RefuserRates()
{
    Env env(QStringLiteral("rev7r4-rates"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7402);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig rf, nb, ho;
    rf.data = nb.data = ho.data = data;
    rf.pref = nb.pref = ho.pref = 1 << 20;
    rf.missing = {{0, sz}};
    rf.missingStays = true;
    nb.naAfterBytes = 1;
    nb.chunk = 1;
    ho.bytesPerSec = 200 << 10;   // about 145 s for the file
    // MX_REV4_RATES_MS: a longer measurement (the honest source slowed to last a minute longer)
    const qint64 span = qEnvironmentVariableIsSet("MX_REV4_RATES_MS") ? qEnvironmentVariable("MX_REV4_RATES_MS").toLongLong() : 120000;
    if (span != 120000) ho.bytesPerSec = int(qMax<qint64>(4096, sz * 1000 / (span + 60000)));
    QList<SearchSource> srcs;
    for (int i = 0; i < 3; ++i) srcs << ed->addSource(QStringLiteral("ed2k://refuser%1").arg(i), rf, QStringLiteral("refuser%1").arg(i));
    srcs << ed->addSource(QStringLiteral("ed2k://nibbler"), nb, QStringLiteral("nibbler"));
    srcs << ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 97.bin"), sz, hashesOf(data, 2), srcs));
    QElapsedTimer clock;
    clock.start();
    QHash<QString, int> at60;
    while (clock.elapsed() < span && env.engine->transfer(id).state != TransferState::Completed) {
        if (at60.isEmpty() && clock.elapsed() >= 60000)
            for (const auto &x : ed->stats) at60[x->uri] += int(x->requests.size());
        QTest::qWait(100);
    }
    const qint64 ms = clock.elapsed();
    QHash<QString, int> n;
    QHash<QString, qint64> served1, minLen;
    for (const auto &x : ed->stats) {
        n[x->uri] += int(x->requests.size());
        served1[x->uri] += x->served;
        for (const auto &r : x->requests) minLen[x->uri] = minLen.contains(x->uri) ? qMin(minLen[x->uri], r.second) : r.second;
    }
    const QVariantMap dbg = env.engine->debugInfo(id);
    for (auto it = n.constBegin(); it != n.constEnd(); ++it)
        qInfo("rev r4 rates: %s asked %d times in %lld ms (%d in the first 60 s), smallest request %lld bytes, served %lld bytes", qPrintable(it.key()),
              it.value(), ms, at60.value(it.key()), minLen.value(it.key()), served1.value(it.key()));
    qInfo("rev r4 rates: split requests %d", dbg.value(QStringLiteral("naSplitRequests")).toInt());
    for (int i = 0; i < 3; ++i) {
        const QString u = QStringLiteral("ed2k://refuser%1").arg(i);
        const qint64 minutes = qMax<qint64>(1, (ms - 60000) / 60000);
        QVERIFY2(n.value(u) - at60.value(u) <= 12 * minutes, qPrintable(QStringLiteral("%1 asked %2 times after the first minute").arg(u).arg(n.value(u) - at60.value(u))));
    }
    QVERIFY(n.value(QStringLiteral("ed2k://honest")) > 0);
    QVERIFY2(env.waitDone(id, span == 120000 ? 150000 : 180000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [rev-aich-617 r4] reviewer (question 4): the honest path. Five sources with the whole file and two with whole parts
// only (parts 0-1, parts 2-4): no refusal, so no split request, no refused piece; the requests are printed (count and
// sizes) to compare builds
void TstEngineAich::revR4HonestPathNoSplit()
{
    Env env(QStringLiteral("rev7r4-honest-path"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(5 * P + 999, 7403);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    QList<SearchSource> srcs;
    for (int i = 0; i < 7; ++i) {
        SourceConfig c;
        c.data = data;
        c.pref = 1 << 20;
        c.bytesPerSec = 4 << 20;
        if (i == 5) c.avail = {{0, 2 * P}};
        if (i == 6) c.avail = {{2 * P, sz}};
        srcs << ed->addSource(QStringLiteral("ed2k://s%1").arg(i), c, QStringLiteral("s%1").arg(i));
    }
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 98.bin"), sz, hashesOf(data, 2), srcs));
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    int count = 0, full = 0, na = 0;
    qint64 total = 0, smallest = -1;
    for (const auto &x : ed->stats) {
        na += x->notAvailable;
        for (const auto &r : x->requests) {
            ++count;
            total += r.second;
            if (r.second == (1 << 20)) ++full;
            smallest = smallest < 0 ? r.second : qMin(smallest, r.second);
        }
    }
    qInfo("rev r4 honest path: %d requests (%d of 1 MiB), %lld bytes asked for a %lld-byte file, smallest %lld; not available %d; split %d", count, full,
          total, sz, smallest, na, dbg.value(QStringLiteral("naSplitRequests")).toInt());
    QCOMPARE(na, 0);
    QCOMPARE(dbg.value(QStringLiteral("naSplitRequests")).toInt(), 0);
    for (int i = 0; i < 7; ++i) QCOMPARE(srcInfo(dbg, QStringLiteral("s%1").arg(i)).strikes, 0);
}

// [rev-aich-617 r4] reviewer (question 2b): what the bisection costs in time and request sizes against an honest pair
// whose maps lie about opposite halves of part 0 (the middle, 4864000, lines up with nothing), against the same file
// from the same two sources with no missing range
void TstEngineAich::revR4StraddleTime_data()
{
    QTest::addColumn<bool>("lies");
    QTest::newRow("lies") << true;
    QTest::newRow("none") << false;
}

void TstEngineAich::revR4StraddleTime()
{
    QFETCH(bool, lies);
    Env env(QStringLiteral("rev7r4-straddle-%1").arg(int(lies)));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 7303);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b;
    a.data = b.data = data;
    a.pref = b.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = 32 << 20;
    if (lies) {
        a.missing = {{P / 2, P}};
        b.missing = {{0, P / 2}};
        a.missingStays = b.missingStays = true;
    }
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    env.engineUp();
    QElapsedTimer clock;
    clock.start();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 99.bin"), sz, hashesOf(data, 2), {sa, sb}));
    // 25-40 s on Linux, more than 120 s with ASan at c2810121
    const bool done = env.waitDone(id, 20000);   // [aich-617] r5 measured 0.7-6.1 s (8 runs each, Linux and ASan side by side): 3 x the worst
    const qint64 ms = clock.elapsed();
    int count = 0, na = 0, tiny = 0;
    qint64 smallest = -1;
    for (const auto &x : ed->stats) {
        na += x->notAvailable;
        for (const auto &r : x->requests) {
            ++count;
            if (r.second < 16 * 1024) ++tiny;
            smallest = smallest < 0 ? r.second : qMin(smallest, r.second);
        }
    }
    const QVariantMap dbg = env.engine->debugInfo(id);
    qInfo("rev r4 straddle (lies %d): done %d in %lld ms; %d requests (%d under 16 KiB, smallest %lld), not available %d, split %d", int(lies), int(done), ms,
          count, tiny, smallest, na, dbg.value(QStringLiteral("naSplitRequests")).toInt());
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [rev-aich-617 r4] reviewer (mutant "mark on our own close" lived): a close of ours releases what the source owned and
// marks nothing. "x" is the only holder of part 0 and sends one byte of it wrong once: the part fails, x owns its
// re-fetch and stalls after one block of it (it keeps the ownership). The user removes x (a ban: closeSlot(failed =
// false)): part 0 has no owner and no source is marked as having given it up
void TstEngineAich::revR4OwnCloseMarksNothing()
{
    Env env(QStringLiteral("rev7r4-own-close"));
    tune(env);
    env.tuning.requestTimeoutMs = 60000;   // nothing times out in the row
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 7405);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig x, y;
    x.data = y.data = data;
    x.pref = y.pref = 1 << 20;
    x.bytesPerSec = 32 << 20;
    y.bytesPerSec = 1 << 20;
    x.avail = {{0, P}};
    x.corrupt = {{5 * B + 1, 5 * B + 2}};
    x.corruptOnce = true;
    x.stallAfterBytes = true;
    x.stallAt = P + B;   // the first copy, then one block of the re-fetch
    y.avail = {{P, sz}};
    const SearchSource sx = ed->addSource(QStringLiteral("ed2k://x"), x, QStringLiteral("x"));
    const SearchSource sy = ed->addSource(QStringLiteral("ed2k://y"), y, QStringLiteral("y"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 99.bin"), sz, hashesOf(data, 2), {sx, sy}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1, 60000);
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("ownedUnits")).toInt() == 1, 30000);   // part 0: x
    QString xid;
    for (const TransferSource &t : env.engine->transfer(id).sources) if (t.user.name == QLatin1String("x")) xid = t.id;
    QVERIFY(!xid.isEmpty());
    env.engine->cancelSource(id, xid);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("ownedUnits")).toInt(), 0, 10000);
    QTest::qWait(300);
    const QVariantMap dbg = env.engine->debugInfo(id);
    qInfo("rev r4 own close: owned %d, isolated %d, given up %d", dbg.value(QStringLiteral("ownedUnits")).toInt(),
          dbg.value(QStringLiteral("isolatedUnits")).toInt(), dbg.value(QStringLiteral("gaveUpUnits")).toInt());
    QCOMPARE(dbg.value(QStringLiteral("gaveUpUnits")).toInt(), 0);
    QCOMPARE(dbg.value(QStringLiteral("isolatedUnits")).toInt(), 1);   // still isolated: whoever fetches it next owns it
}

// [aich-617] r5 how often the debug info says `needle` gave unit `unit` up (0: never or forgotten)
int gaveUpCount(const QVariantMap &dbg, qint64 unit, const QString &needle)
{
    const QVariantMap m = dbg.value(QStringLiteral("gaveUpCounts")).toMap();
    for (auto it = m.constBegin(); it != m.constEnd(); ++it)
        if (it.key().startsWith(QString::number(unit) + QLatin1Char(' ')) && it.key().contains(needle)) return it.value().toInt();
    return 0;
}

// [aich-617] r5 (H-1) colluding givers and an honest source marked once. Each "giver" says it has the whole file, sends
// block 5 of part 0 wrong every time and answers "not available" for the second half of part 0, for ever. "honest" has
// the whole file and sends only right bytes, slowly. After the first failure honest has its slow moment in part 0: a
// request that times out (marked: it gave the part up once), or an ed3k give-back of its requests (its turn passed: no
// mark). The givers refused a piece of the part: they are no whole holders, and of two that gave it up the one that did
// so less often fetches it: honest fetches it alone, its strikes stay 0 (at c2810121 the honest source was struck from
// the 4th failure and banned at the 6th); the download ends right. "stallers": the givers send nothing for the second
// half instead of refusing it (their requests there time out): they stay whole holders by their maps, and only the
// counts tell them from honest (marked once, they at every attempt)
void TstEngineAich::collusionHonestMarkedOnce_data()
{
    QTest::addColumn<int>("givers");
    QTest::addColumn<bool>("giveBack");
    QTest::addColumn<bool>("stallers");
    QTest::newRow("two, timeout") << 2 << false << false;
    QTest::newRow("three, timeout") << 3 << false << false;
    QTest::newRow("two, give-back") << 2 << true << false;
    QTest::newRow("three, give-back") << 3 << true << false;
    QTest::newRow("two stallers, timeout") << 2 << false << true;
    QTest::newRow("three stallers, give-back") << 3 << true << true;
}

void TstEngineAich::collusionHonestMarkedOnce()
{
    QFETCH(int, givers);
    QFETCH(bool, giveBack);
    QFETCH(bool, stallers);
    Env env(QStringLiteral("aich-collude-%1-%2-%3").arg(givers).arg(int(giveBack)).arg(int(stallers)));
    tune(env);
    env.tuning.requestTimeoutMs = 2000;
    env.tuning.sourceRetryBaseMs = 100;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7501 + givers);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig g, ho;
    g.data = ho.data = data;
    g.pref = ho.pref = 1 << 20;
    g.bytesPerSec = 32 << 20;
    ho.bytesPerSec = 1 << 20;
    g.corrupt = {{5 * B + 1, 5 * B + 2}};
    if (stallers) {
        g.stallRanges = {{P / 2, P}};
    } else {
        g.missing = {{P / 2, P}};
        g.missingStays = true;
    }
    QList<SearchSource> srcs;
    for (int i = 0; i < givers; ++i) srcs << ed->addSource(QStringLiteral("ed2k://giver%1").arg(i), g, QStringLiteral("giver%1").arg(i));
    srcs << ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 110.bin"), sz, hashesOf(data, 2), srcs));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 1, 30000);
    const QString hu = QStringLiteral("ed2k://honest");
    auto honestStat = [&](bool back) { int n = 0; for (const auto &x : ed->stats) if (x->uri == hu) n += back ? x->givenBack : x->cancelCount; return n; };
    const int before = honestStat(giveBack);
    changeSource(ed, hu, [giveBack](SourceConfig &x) { (giveBack ? x.giveBackRanges : x.stallRanges) = {{0, P}}; }, false);
    QTRY_VERIFY_WITH_TIMEOUT(honestStat(giveBack) > before, 30000);
    QTest::qWait(50);
    const int marks = gaveUpCount(env.engine->debugInfo(id), 0, QStringLiteral("honest"));
    changeSource(ed, hu, [](SourceConfig &x) { x.giveBackRanges.clear(); x.stallRanges.clear(); }, false);
    int honestMost = 0, honestBanAt = -1;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 90000 && env.engine->transfer(id).state != TransferState::Completed) {
        const QVariantMap d = env.engine->debugInfo(id);
        honestMost = qMax(honestMost, srcInfo(d, QStringLiteral("honest")).strikes);
        if (srcInfo(d, QStringLiteral("honest")).banned) { honestBanAt = d.value(QStringLiteral("unitFailures")).toInt(); break; }
        QTest::qWait(50);
    }
    const bool done = env.waitDone(id, 500);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report(qPrintable(QStringLiteral("%1 givers, honest marked once").arg(givers)), sz, served(ed), dbg);
    int giverStrikes = 0;
    for (int i = 0; i < givers; ++i) giverStrikes += srcInfo(dbg, QStringLiteral("giver%1").arg(i)).strikes + (srcInfo(dbg, QStringLiteral("giver%1").arg(i)).banned ? 100 : 0);
    qInfo("collusion (%d givers, %s): honest marked %d; done %d; unit failures %d; honest most strikes %d, banned at %d; givers' strikes %d (+100 a ban)",
          givers, giveBack ? "give-back" : "timeout", marks, int(done), dbg.value(QStringLiteral("unitFailures")).toInt(), honestMost, honestBanAt, giverStrikes);
    QCOMPARE(marks, giveBack ? 0 : 1);   // a give-back marks nothing, a timeout once
    QCOMPARE(honestMost, 0);
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [aich-617] r5 (L-4) a timeout gives up and marks only the units of the request that timed out. "x" has the whole
// file (1 MiB/s, two requests at a time) but never sends the last block of part 0 (its requests there time out, again
// and again: part 0 cannot verify); it sends one byte of part 1 wrong once: part 1 fails, is isolated, and x (its only
// holder) fetches it again and owns it. Each timeout in part 0 then leaves part 1 x's own and unmarked (6.17 r4: a
// timeout gave up and marked every unit the source owned; part 1 was taken from its only holder at each one). Its
// requests in part 1 bring data between the timeouts: never three failures in a row, never closed
void TstEngineAich::timeoutMarksOnlyItsUnit()
{
    Env env(QStringLiteral("aich-timeout-unit"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7511);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig x, y;
    x.data = y.data = data;
    x.pref = y.pref = 1 << 20;
    x.bytesPerSec = 1 << 20;
    x.maxPending = 2;
    y.bytesPerSec = 32 << 20;
    x.corrupt = {{P + 5 * B + 1, P + 5 * B + 2}};
    x.corruptOnce = true;
    x.stallRanges = {{P - B, P}};
    y.avail = {{2 * P, sz}};
    const SearchSource sx = ed->addSource(QStringLiteral("ed2k://x"), x, QStringLiteral("x"));
    const SearchSource sy = ed->addSource(QStringLiteral("ed2k://y"), y, QStringLiteral("y"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 111.bin"), sz, hashesOf(data, 2), {sx, sy}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() == 1
                             && env.engine->debugInfo(id).value(QStringLiteral("ownedUnits")).toInt() == 1, 90000);   // part 1, x its owner
    auto cancels = [&] { int n = 0; for (const auto &s2 : ed->stats) if (s2->uri == QLatin1String("ed2k://x")) n += s2->cancelCount; return n; };
    const int c0 = cancels();
    QTRY_VERIFY_WITH_TIMEOUT(cancels() > c0, 30000);   // a request in part 0 timed out since
    const QVariantMap d = env.engine->debugInfo(id);
    qInfo("timeout in part 0: x gave up part 0 %d times, part 1 %d times; units owned %d; x open %d", gaveUpCount(d, 0, QStringLiteral("|x")),
          gaveUpCount(d, P, QStringLiteral("|x")), d.value(QStringLiteral("ownedUnits")).toInt(), int(ed->source(QStringLiteral("ed2k://x")) != nullptr));
    QCOMPARE(gaveUpCount(d, P, QStringLiteral("|x")), 0);
    QCOMPARE(d.value(QStringLiteral("ownedUnits")).toInt(), 1);
    changeSource(ed, QStringLiteral("ed2k://x"), [](SourceConfig &c) { c.stallRanges.clear(); }, false);
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [aich-617] r5 (M-1) two honest sources whose maps say "the whole file", "a" lacking the second half of part 0, "b"
// the first (the middle, 4864000, lines up with no request): each refused range is left out of the refuser while the
// other offers it; the 1 MiB request across the middle both refused is found in probes, each source from the end it
// has (one probe at a time, halved when refused, doubled when served, no pause for a refused probe). Measured 1.8-5.7 s
// (8 runs on Linux, 8 with ASan); the limit is 3 x the worst of the four opposite-lies rows. Printed: the time and the
// requests under 16 KiB
void TstEngineAich::oppositeLiesFindTheEdge()
{
    Env env(QStringLiteral("aich-opposite-edge"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 7512);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, b;
    a.data = b.data = data;
    a.pref = b.pref = 1 << 20;
    a.bytesPerSec = b.bytesPerSec = 32 << 20;
    a.missing = {{P / 2, P}};
    b.missing = {{0, P / 2}};
    a.missingStays = b.missingStays = true;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://b"), b, QStringLiteral("b"));
    env.engineUp();
    QElapsedTimer clock;
    clock.start();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 112.bin"), sz, hashesOf(data, 2), {sa, sb}));
    const bool done = env.waitDone(id, 20000);   // [aich-617] r5 measured 0.7-6.1 s (8 runs each, Linux and ASan side by side): 3 x the worst
    const qint64 ms = clock.elapsed();
    int tiny = 0, one = 0, na = 0;
    for (const auto &x : ed->stats) {
        na += x->notAvailable;
        for (const auto &r : x->requests) { tiny += r.second < 16 * 1024 ? 1 : 0; one += r.second == 1 ? 1 : 0; }
    }
    qInfo("opposite lies: done %d in %lld ms; %d requests under 16 KiB (%d of 1 byte), not available %d, probes %d", int(done), ms, tiny, one, na,
          env.engine->debugInfo(id).value(QStringLiteral("naSplitRequests")).toInt());
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QCOMPARE(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt(), 0);
}

// [aich-617] r5 (L-2) what refusers refused is fetched from a source that did not refuse it in requests of the usual
// size, not in the pieces they refused. Two "refusers" say they have the whole file and answer "not available" for
// everything; an "alternator" sends one byte of each request and refuses the rest; "honest" has everything. Every
// request honest gets is 16 KiB or more (or ends at the end of the file). (6.17 r4: 1-byte requests reached it)
void TstEngineAich::refusersLeaveHonestNormal()
{
    Env env(QStringLiteral("aich-refusers-normal"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7513);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig rf, nb, ho;
    rf.data = nb.data = ho.data = data;
    rf.pref = nb.pref = ho.pref = 1 << 20;
    rf.missing = {{0, sz}};
    rf.missingStays = true;
    nb.naAfterBytes = 1;
    nb.chunk = 1;
    ho.bytesPerSec = 4 << 20;
    QList<SearchSource> srcs;
    for (int i = 0; i < 2; ++i) srcs << ed->addSource(QStringLiteral("ed2k://refuser%1").arg(i), rf, QStringLiteral("refuser%1").arg(i));
    srcs << ed->addSource(QStringLiteral("ed2k://alternator"), nb, QStringLiteral("alternator"));
    srcs << ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 113.bin"), sz, hashesOf(data, 2), srcs));
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    int n = 0, small = 0;
    qint64 smallest = -1;
    for (const auto &x : ed->stats) {
        if (x->uri != QLatin1String("ed2k://honest")) continue;
        for (const auto &r : x->requests) {
            ++n;
            smallest = smallest < 0 ? r.second : qMin(smallest, r.second);
            if (r.second < 16 * 1024 && r.first + r.second != sz) ++small;
        }
    }
    int refAsks = 0, refSmall = 0;
    for (const auto &x : ed->stats)
        if (x->uri.startsWith(QLatin1String("ed2k://refuser")))
            for (const auto &r : x->requests) { ++refAsks; refSmall += r.second < 16 * 1024 ? 1 : 0; }
    qInfo("refusers: honest asked %d times, smallest %lld bytes, %d under 16 KiB before the end of the file; the refusers asked %d times (%d under 16 KiB)",
          n, smallest, small, refAsks, refSmall);
    QCOMPARE(small, 0);
}

// [aich-617] r5 (M-1) what a source refused is not asked of it in probes while another source offers it: "r" says it
// has the whole file but lacks 1 MiB in the middle of part 0; "honest" has everything, slowly. r fetches the rest and
// is asked that MiB once (its refusal); while honest fetches it r is asked nothing of it, not in pieces either (a probe
// of what another offers would halve down to single bytes there, without a pause: 56 requests there). Seen: 3-4 (the
// two requests that reach into the MiB, one or two more around the endgame); the limit is 6
void TstEngineAich::refuserLeftOutWhileOffered()
{
    Env env(QStringLiteral("aich-refuser-left-out"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 7518);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig r, ho;
    r.data = ho.data = data;
    r.pref = ho.pref = 1 << 20;
    r.bytesPerSec = 32 << 20;
    ho.bytesPerSec = 256 << 10;
    const qint64 holeOff = P / 2, holeEnd = P / 2 + (1 << 20);
    r.missing = {{holeOff, holeEnd}};
    r.missingStays = true;
    r.queuedMs = 2000;   // honest is ready first: with nobody else offering it, what r refused is probed (as it should)
    const SearchSource sr = ed->addSource(QStringLiteral("ed2k://r"), r, QStringLiteral("r"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 118.bin"), sz, hashesOf(data, 2), {sr, sh}));
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    int inHole = 0, na = 0;
    for (const auto &x : ed->stats) {
        if (x->uri != QLatin1String("ed2k://r")) continue;
        na += x->notAvailable;
        for (const auto &q : x->requests) inHole += (q.first < holeEnd && q.first + q.second > holeOff) ? 1 : 0;
    }
    qInfo("refuser left out: r asked %d times for what it lacks (\"not available\" %d)", inHole, na);
    QVERIFY2(inHole <= 6, "a source was asked again and again for what it refused while another source offered it");
}

// [aich-617] r5 (L-3) a source counts as offering a piece another refused only when it is ready, trusted and not in a
// "not available" pause. "a" has the whole file but refuses 100 bytes in the middle of part 0 for a while (its map
// says "all"); "o" offers them too but is remotely queued for 10 minutes / is a candidate of another network (not
// trusted) that sends nothing / refuses everything it is asked but those bytes, where it sends nothing. a gets its
// bytes (no new map): asked again after its pause, the download ends
void TstEngineAich::offeringNeedsReadyTrustedUnpaused_data()
{
    QTest::addColumn<QString>("kind");
    QTest::newRow("queued") << QStringLiteral("queued");
    QTest::newRow("untrusted") << QStringLiteral("untrusted");
    QTest::newRow("paused") << QStringLiteral("paused");
}

void TstEngineAich::offeringNeedsReadyTrustedUnpaused()
{
    QFETCH(QString, kind);
    Env env(QStringLiteral("aich-offering-%1").arg(kind));
    tune(env);
    env.tuning.requestTimeoutMs = 300000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(P + 999, 7514);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, o;
    a.data = o.data = data;
    a.pref = o.pref = 1 << 20;
    a.bytesPerSec = o.bytesPerSec = 32 << 20;
    a.missing = {{P / 2, P / 2 + 100}};
    a.missingStays = true;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    SearchSource so;
    if (kind == QLatin1String("queued")) {
        o.queuedMs = 600000;
        so = ed->addSource(QStringLiteral("ed2k://o"), o, QStringLiteral("o"));
    } else if (kind == QLatin1String("untrusted")) {
        o.stallAfterBytes = true;
        o.stallAt = 0;
        so = gn->addSource(QStringLiteral("gnut://9.0.0.3/ep114.bin"), o, QStringLiteral("o"));
        so.extra.insert(QStringLiteral("candidate"), true);
        so.extra.insert(QStringLiteral("hashes"), hashesOf(data, 1).toVariant());
    } else {
        o.missing = {{0, P / 2}, {P / 2 + 100, sz}};
        o.missingStays = true;
        o.stallRanges = {{P / 2, P / 2 + 100}};
        so = ed->addSource(QStringLiteral("ed2k://o"), o, QStringLiteral("o"));
    }
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 114.bin"), sz, hashesOf(data, 2), {sa, so}));
    QTRY_VERIFY_WITH_TIMEOUT(srcInfo(env.engine->debugInfo(id), QStringLiteral("|a")).naRefused > 0, 60000);
    // a found what it lacks (its refusals searched down to single bytes): all but those 100 bytes are in
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("held")).toLongLong(), sz - 100, 60000);
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &c) { c.missing.clear(); }, false);   // its bytes, no new map
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [aich-617] r5 (L-3) a source that announces its map again after each refusal neither offers again what it refused
// nor is asked again at once. "c" says it has the whole file, lacks 100 bytes in the middle of part 0 and announces
// its (same) map after every "not available"; "a" refuses those bytes once for a while too, then has them (no new
// map). a gets them, the download ends; c is asked those bytes no more often than a refuser in its pauses
void TstEngineAich::announcerKeepsNobodyOut()
{
    Env env(QStringLiteral("aich-announcer"));
    tune(env);
    env.tuning.requestTimeoutMs = 300000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P + 999, 7515);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig a, c;
    a.data = c.data = data;
    a.pref = c.pref = 1 << 20;
    a.bytesPerSec = c.bytesPerSec = 32 << 20;
    a.missing = c.missing = {{P / 2, P / 2 + 100}};
    a.missingStays = c.missingStays = true;
    c.announceOnRefusal = true;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://a"), a, QStringLiteral("a"));
    const SearchSource sc = ed->addSource(QStringLiteral("ed2k://c"), c, QStringLiteral("c"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 115.bin"), sz, hashesOf(data, 2), {sa, sc}));
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("held")).toLongLong(), sz - 100, 60000);
    QTest::qWait(5000);
    auto naC = [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://c")) n += x->notAvailable; return n; };
    const int n0 = naC();
    QTest::qWait(10000);
    const int n1 = naC();
    changeSource(ed, QStringLiteral("ed2k://a"), [](SourceConfig &x) { x.missing.clear(); }, false);
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    qInfo("announcer: \"not available\" from c %d, then %d in 10 s", n0, n1 - n0);
    QVERIFY2(n1 - n0 <= 12, "a source announcing its map after each refusal was asked again at once");
}

// [aich-617] r5 an alternator (one byte of each request, then "not available": about 70 requests a second on
// loopback at 6.17 r4) is paused as a refuser is: a few bytes then a refusal are no data. Beside it a slow honest
// source; over 60 s the alternator is asked no more often than the refuser of refuserNotAskedInAStorm (12, and 2)
void TstEngineAich::alternatorNotAskedInAStorm()
{
    Env env(QStringLiteral("aich-alternator"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7516);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig nb, ho;
    nb.data = ho.data = data;
    nb.pref = ho.pref = 1 << 20;
    nb.naAfterBytes = 1;
    nb.chunk = 1;
    ho.bytesPerSec = 200 << 10;   // about 145 s for the file
    const SearchSource sn = ed->addSource(QStringLiteral("ed2k://alternator"), nb, QStringLiteral("alternator"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 116.bin"), sz, hashesOf(data, 2), {sn, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(ed->source(QStringLiteral("ed2k://alternator")) && !ed->source(QStringLiteral("ed2k://alternator"))->requests.isEmpty(), 30000);
    QTest::qWait(60000);
    int asks = 0;
    for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://alternator")) asks += int(x->requests.size());
    qInfo("alternator: asked %d times in 60 s", asks);
    QVERIFY2(asks <= 12 + 2, "an alternator was asked more often than a refuser");
    Q_UNUSED(id)
}

// [aich-617] r5 the refused set's bound: 256 ranges are kept, the 257th (no neighbour to merge with) forgets them all
// (the source is asked as before r4, after its pause); neighbours merge and count once
void TstEngineAich::refusedSetBound()
{
    mx::engine::SourceSlot s;
    for (int i = 0; i < 256; ++i) s.naRefuse(qint64(i) * 10, qint64(i) * 10 + 1, 256);
    QCOMPARE(s.naRefused.count(), 256);
    s.naRefuse(5000, 5001, 256);
    QCOMPARE(s.naRefused.count(), 0);
    for (int i = 0; i < 1000; ++i) s.naRefuse(i, i + 1, 256);   // neighbours: one range
    QCOMPARE(s.naRefused.count(), 1);
    QCOMPARE(s.naRefused.total(), qint64(1000));
}

// [aich-617] r5 (L-5) a part whose failures without a verdict were saved is isolated first after a restart: its first
// failure in the new run strikes nobody. "liar" has the first half of part 0 and sends block 5 wrong every time,
// "honest" the second half and the rest: neither can be the part's only source; each failure has both as senders.
// 3 failures before the stop (no strike: the black box waits), the stop, the 4th failure after the start: no strike
// yet, the part isolated (6.17 r4: every sender struck at once, the honest one too)
void TstEngineAich::restartIsolatesFirst()
{
    Env env(QStringLiteral("aich-restart-isolates"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(2 * P + 999, 7517);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig l, h;
    l.data = h.data = data;
    l.pref = h.pref = 1 << 20;
    l.bytesPerSec = h.bytesPerSec = 8 << 20;
    l.avail = {{0, P / 2}};
    l.corrupt = {{5 * B + 1, 5 * B + 2}};
    l.stallAfterBytes = true;   // three copies of its half before the stop
    l.stallAt = 3 * (P / 2);
    h.avail = {{P / 2, sz}};
    const QString lu = QStringLiteral("ed2k://liar"), hu = QStringLiteral("ed2k://honest");
    const SearchSource sl = ed->addSource(lu, l, QStringLiteral("liar"));
    const SearchSource sh = ed->addSource(hu, h, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 117.bin"), sz, hashesOf(data, 2), {sl, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 3, 60000);
    QTest::qWait(500);
    QCOMPARE(srcInfo(env.engine->debugInfo(id), QStringLiteral("honest")).strikes, 0);
    QCOMPARE(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt(), 3);
    env.engineDown(true);
    ed->configs[lu].stallAfterBytes = false;
    env.engineUp();
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 1, 60000);   // counted per run
    QTest::qWait(200);
    const QVariantMap d = env.engine->debugInfo(id);
    qInfo("after the start: failures %d, honest strikes %d, liar strikes %d, isolated %d", d.value(QStringLiteral("unitFailures")).toInt(),
          srcInfo(d, QStringLiteral("honest")).strikes, srcInfo(d, QStringLiteral("liar")).strikes, d.value(QStringLiteral("isolatedUnits")).toInt());
    QCOMPARE(srcInfo(d, QStringLiteral("honest")).strikes, 0);
    QCOMPARE(d.value(QStringLiteral("isolatedUnits")).toInt(), 1);
}

// [rev-aich-617 r5] reviewer: H-1 with a giver whose map tells the truth. "giver" has the first half of part 0 and the
// parts after it (its map says so: no refusal, no give-up, its count stays 0) and sends block 5 wrong every time;
// "honest" has everything, slowly. After the first failure honest has one slow moment in part 0 (a request times out:
// it gave the part up once). r5 lets a whole holder keep a partial one out only when its count is not above the
// partial one's ("gaveUp(o) <= gaveUp(s)"), and skips in the "better track record" loop every source whose count is
// above s's, even for an s that AICH avoids. Must hold: honest is never struck, the download ends right
void TstEngineAich::revR5PartialGiverHonestMarked_data()
{
    QTest::addColumn<bool>("withRoot");
    QTest::newRow("noRoot") << false;
    QTest::newRow("root") << true;
}

void TstEngineAich::revR5PartialGiverHonestMarked()
{
    QFETCH(bool, withRoot);
    Env env(QStringLiteral("rev7r5-partial-giver-%1").arg(int(withRoot)));
    tune(env);
    env.tuning.requestTimeoutMs = 2000;
    env.tuning.sourceRetryBaseMs = 100;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7521);
    const qint64 sz = data.size();
    const AichTree t = aichOf(data);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig g, ho;
    g.data = ho.data = data;
    g.pref = ho.pref = 1 << 20;
    g.bytesPerSec = 32 << 20;
    ho.bytesPerSec = 1 << 20;
    g.corrupt = {{5 * B + 1, 5 * B + 2}};   // always
    g.avail = {{0, P / 2}, {P, sz}};
    if (withRoot) {
        g.aichRoot = ho.aichRoot = t.root;
        g.aichAnswer = ho.aichAnswer = [sz, t](qint64 part) { return entriesOf(sz, part, t); };
    }
    const SearchSource sg = ed->addSource(QStringLiteral("ed2k://giver"), g, QStringLiteral("giver"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    FileHashes h = hashesOf(data, 2);
    if (withRoot) h.aich = t.root;
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 120.bin"), sz, h, {sg, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 1, 30000);
    const QString hu = QStringLiteral("ed2k://honest");
    auto cancels = [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == hu) n += x->cancelCount; return n; };
    const int c0 = cancels();
    changeSource(ed, hu, [](SourceConfig &x) { x.stallRanges = {{0, P}}; }, false);
    QTRY_VERIFY_WITH_TIMEOUT(cancels() > c0, 30000);
    QTest::qWait(50);
    const int marks = gaveUpCount(env.engine->debugInfo(id), 0, QStringLiteral("honest"));
    changeSource(ed, hu, [](SourceConfig &x) { x.stallRanges.clear(); }, false);
    int honestMost = 0, honestBanAt = -1;
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 90000 && env.engine->transfer(id).state != TransferState::Completed) {
        const QVariantMap d = env.engine->debugInfo(id);
        honestMost = qMax(honestMost, srcInfo(d, QStringLiteral("honest")).strikes);
        if (srcInfo(d, QStringLiteral("honest")).banned) { honestBanAt = d.value(QStringLiteral("unitFailures")).toInt(); break; }
        QTest::qWait(50);
    }
    const bool done = env.waitDone(id, 500);
    const QVariantMap dbg = env.engine->debugInfo(id);
    report("rev r5 partial giver, honest marked once", sz, served(ed), dbg);
    qInfo("rev r5 partial giver (root %d): honest marked %d; done %d; unit failures %d; honest most strikes %d, banned at %d; giver strikes %d banned %d; status %s",
          int(withRoot), marks, int(done), dbg.value(QStringLiteral("unitFailures")).toInt(), honestMost, honestBanAt,
          srcInfo(dbg, QStringLiteral("giver")).strikes, int(srcInfo(dbg, QStringLiteral("giver")).banned), qPrintable(env.info(id).statusText));
    // [aich-617] r6 fixed (an AICH-avoided source is kept out by any able source, whatever its count)
    // [rev-aich-617 r5] reviewer: open at 55abcb2b with a root: download.cpp:3776 skips every source with a count above
    // s's even for an s that AICH avoids (the proven sender of block 5): marked once, honest never replaces it there and
    // the giver fetches block 5 again: 3 failures in 9 runs of 10, 4 in one (honest struck once, the fallback after
    // kFailsNoVerdict). With "an avoided s is kept out by any able source, marked or not": 2 failures, honest 0 strikes
    QVERIFY2(dbg.value(QStringLiteral("unitFailures")).toInt() <= 2, "the proven sender of the bad block fetched it again after the honest source was marked");
    QCOMPARE(honestMost, 0);
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [rev-aich-617 r5] reviewer: givingBack() as a staller. "honest" has the whole file and sends one byte of part 0
// wrong once (a transfer error: part 0 fails, isolated, honest its only sender). "waiter" has the whole file and sends
// parts 1 and 2 well, but gives back (givingBack(): an ed3k source waiting for its turn at an uploader that keeps the
// slot on our other download, or a Soulseek source that cannot go back) every request in part 0, for ever. It is no
// contributor of the failure, not in a pause, its give-up count stays 0: the "better track record" keeps honest out of
// part 0 while waiter is asked part 0 every 250 ms. Must hold: part 0 comes again from honest, the download ends
void TstEngineAich::revR5GiveBackHoldsIsolated()
{
    Env env(QStringLiteral("rev7r5-giveback-holds"));
    tune(env);
    env.tuning.requestTimeoutMs = 3000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7522);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig w, ho;
    w.data = ho.data = data;
    w.pref = ho.pref = 1 << 20;
    w.bytesPerSec = ho.bytesPerSec = 8 << 20;
    ho.corrupt = {{5 * B + 1, 5 * B + 2}};
    ho.corruptOnce = true;
    w.giveBackRanges = {{0, P}};
    const SearchSource sw = ed->addSource(QStringLiteral("ed2k://waiter"), w, QStringLiteral("waiter"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 121.bin"), sz, hashesOf(data, 2), {sw, sh}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 1, 30000);
    auto backs = [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://waiter")) n += x->givenBack; return n; };
    const int b0 = backs();
    QElapsedTimer clock;
    clock.start();
    const bool done = env.waitDone(id, 60000);
    const qint64 ms = clock.elapsed();
    const QVariantMap dbg = env.engine->debugInfo(id);
    qInfo("rev r5 give-back holder: done %d in %lld ms; waiter gave back %d requests meanwhile (%.1f a second); unit failures %d; status %s",
          int(done), ms, backs() - b0, (backs() - b0) * 1000.0 / qMax<qint64>(1, ms), dbg.value(QStringLiteral("unitFailures")).toInt(),
          qPrintable(env.info(id).statusText));
    // [aich-617] r6 fixed (a source whose requests in the unit went back is no better source there until it sends data)
    // [rev-aich-617 r5] reviewer: open at 55abcb2b (6.7 give-backs a second for 60 s, part 0 never asked of honest)
    QVERIFY2(done, "an isolated part held for ever by a source that gives every request in it back for later");
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(!srcInfo(dbg, QStringLiteral("honest")).banned);
}

// [aich-617] r6 a source waiting for its turn (an ed3k source holds each request 40 s, Busy, sends nothing, then gives
// it back for later) holds nothing away from a source that serves at once. "honest" has the whole file (8 MiB/s);
// "waiter" has it too and holds every request it is asked (the request timeout is above the hold, as in OctoMX: 60 s
// and 40 s). Each variant runs honest alone, then beside the waiter, and prints both times.
// plain: the waiter is no owner of a plain range; what it holds is taken away from it as slow (or fetched again by
// honest in the endgame): the times are about the same. plainNoSlow: the same without slow replacement (the endgame
// only).
// isolated: honest sends a byte of part 0 wrong once: part 0 is isolated and the waiter may own it at its first ask;
// [aich-617] cut (6.17): a slow replacement does not end an ownership (6.18), so it owns it for its first hold, gives
// it back and owns it no more until it sends data there: about one hold, not two.
// isolatedNoSlow: no slow replacement (a source the user prefers is never replaced): the waiter owns part 0 for its
// first hold (25 s here), gives it back and owns it no more until it sends data there: about one hold, not two
void TstEngineAich::waiterHoldsNothingBack_data()
{
    QTest::addColumn<bool>("isolated");
    QTest::addColumn<bool>("slowOff");
    QTest::newRow("plain") << false << false;
    QTest::newRow("plainNoSlow") << false << true;
    QTest::newRow("isolated") << true << false;
    QTest::newRow("isolatedNoSlow") << true << true;
}

void TstEngineAich::waiterHoldsNothingBack()
{
    QFETCH(bool, isolated);
    QFETCH(bool, slowOff);
    const int hold = slowOff && isolated ? 25000 : 40000;
    const QByteArray data = randomBytes(3 * P + 999, 7523);
    const qint64 sz = data.size();
    auto run = [&](bool withWaiter, qint64 *ms, int *backs) {
        Env env(QStringLiteral("aich-waiter-%1-%2-%3").arg(int(isolated)).arg(int(slowOff)).arg(int(withWaiter)));
        tune(env);
        env.tuning.requestTimeoutMs = hold + hold / 2;   // the hold never times out
        if (slowOff) env.tuning.slowForMs = 600000;
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
        SourceConfig w, ho;
        w.data = ho.data = data;
        w.pref = ho.pref = 1 << 20;
        ho.bytesPerSec = 8 << 20;
        w.holdGiveBackMs = hold;
        if (isolated) {
            ho.corrupt = {{5 * B + 1, 5 * B + 2}};
            ho.corruptOnce = true;
        }
        QList<SearchSource> srcs{ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"))};
        if (withWaiter) srcs << ed->addSource(QStringLiteral("ed2k://waiter"), w, QStringLiteral("waiter"));
        env.engineUp();
        QElapsedTimer clock;
        clock.start();
        const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 122.bin"), sz, hashesOf(data, 2), srcs));
        const bool done = env.waitDone(id, 150000);
        *ms = clock.elapsed();
        *backs = 0;
        for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://waiter")) *backs += x->givenBack;
        QVERIFY2(done, qPrintable(env.info(id).statusText));
        QCOMPARE(readFile(env.info(id).savePath), data);
    };
    qint64 alone = 0, beside = 0;
    int b0 = 0, b1 = 0;
    run(false, &alone, &b0);
    if (QTest::currentTestFailed()) return;
    run(true, &beside, &b1);
    if (QTest::currentTestFailed()) return;
    qInfo("waiter (%s, hold %d ms): honest alone %lld ms, beside the waiter %lld ms (it gave back %d requests)",
          QTest::currentDataTag(), hold, alone, beside, b1);
    if (!isolated) QVERIFY2(beside <= 2 * alone + 3000, "a source waiting for its turn held ranges away from a source that serves at once");
    else QVERIFY2(beside <= alone + hold + 15000, "a source waiting for its turn owned the isolated part again after it gave it back");
}


// [aich-617] r6 a source that gave an isolated part back owns it no more when it is asked again before another
// holder is. "honest" sends a byte of part 0 wrong once; part 0 is isolated and honest, its only holder then, owns it;
// then it stalls every request in part 0 until one times out (it gave the part up, counted: kept out while another
// holder is ready) and its map no longer shows part 0 (it is not asked for it again). "waiter" says it has parts 1 to 3, after the failure the whole file, and holds every request 20 s
// before it gives it back; "late" says it has parts 1 to 3 and, 600 ms after the waiter gave its first request in part
// 0 back (it is asked again 250 ms after that: kGiveBackWaitMs), the whole file. No slow replacement. r5 made the
// waiter the owner again at its second ask and late waited 20 s more. Must hold: done within 15 s of late's new map
// [aich-617] cut (6.17): honest gives part 0 up by a timeout, not by a map without it (a new map does not end an
// ownership in 6.17)
void TstEngineAich::waiterNoOwnerAgain()
{
    Env env(QStringLiteral("aich-waiter-owner"));
    tune(env);
    env.tuning.requestTimeoutMs = 30000;   // above the hold
    env.tuning.slowForMs = 600000;
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7525);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig w, ho, la;
    w.data = ho.data = la.data = data;
    w.pref = ho.pref = la.pref = 1 << 20;
    ho.bytesPerSec = la.bytesPerSec = 8 << 20;
    ho.corrupt = {{5 * B + 1, 5 * B + 2}};
    ho.corruptOnce = true;
    w.holdGiveBackMs = 20000;
    w.avail = la.avail = {{P, sz}};
    const SearchSource sw = ed->addSource(QStringLiteral("ed2k://waiter"), w, QStringLiteral("waiter"));
    const SearchSource sh = ed->addSource(QStringLiteral("ed2k://honest"), ho, QStringLiteral("honest"));
    const SearchSource sl = ed->addSource(QStringLiteral("ed2k://late"), la, QStringLiteral("late"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 124.bin"), sz, hashesOf(data, 2), {sw, sh, sl}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 1, 30000);
    QTRY_COMPARE_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("ownedUnits")).toInt(), 1, 30000);   // honest
    auto honestCancels = [&] { int n = 0; for (const auto &x : ed->stats) if (x->uri == QLatin1String("ed2k://honest")) n += x->cancelCount; return n; };
    const int hc0 = honestCancels();
    changeSource(ed, QStringLiteral("ed2k://honest"), [](SourceConfig &x) { x.stallRanges = {{0, P}}; }, false);
    changeSource(ed, QStringLiteral("ed2k://waiter"), [sz](SourceConfig &x) { x.avail = {{0, sz}}; }, true);
    QTRY_VERIFY_WITH_TIMEOUT(honestCancels() > hc0, 45000);   // its request in part 0 timed out: it owns the part no more
    changeSource(ed, QStringLiteral("ed2k://honest"), [sz](SourceConfig &x) { x.avail = {{P, sz}}; }, true);
    auto backsInPart0 = [&] {
        int n = 0;
        for (const auto &x : ed->stats)
            if (x->uri == QLatin1String("ed2k://waiter")) for (qint64 o : std::as_const(x->givenBackAt)) n += o < P;
        return n;
    };
    QTRY_VERIFY_WITH_TIMEOUT(backsInPart0() >= 1, 40000);   // the waiter's hold (20 s)
    QTest::qWait(600);
    changeSource(ed, QStringLiteral("ed2k://late"), [sz](SourceConfig &x) { x.avail = {{0, sz}}; }, true);
    QElapsedTimer clock;
    clock.start();
    const bool done = env.waitDone(id, 30000);
    const qint64 ms = clock.elapsed();
    qInfo("waiter asked again: done %d %lld ms after late's new map; waiter gave back %d requests in part 0; status %s", int(done), ms,
          backsInPart0(), qPrintable(env.info(id).statusText));
    QVERIFY2(done, qPrintable(env.info(id).statusText));
    QVERIFY2(ms <= 15000, "a source that gave an isolated part back owned it again at its next ask");
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [aich-617] r6 a source that gives an isolated part back is no whole holder of it. "first" has the first half of
// part 0 (and parts 1 to 3) and sends a byte of it wrong once; "second" has the second half (and parts 1 to 3);
// "waiter" has the whole file and gives back every request in part 0 at once. Part 0 is isolated; first and second
// hold a piece of it each and the waiter all of it: r5 kept both partial ones out for the whole holder for ever.
// Must hold: done
void TstEngineAich::giveBackNoWholeHolder()
{
    Env env(QStringLiteral("aich-giveback-whole"));
    tune(env);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 7526);
    const qint64 sz = data.size();
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig w, f, sc;
    w.data = f.data = sc.data = data;
    w.pref = f.pref = sc.pref = 1 << 20;
    w.bytesPerSec = f.bytesPerSec = sc.bytesPerSec = 8 << 20;
    f.avail = {{0, P / 2}, {P, sz}};
    sc.avail = {{P / 2, sz}};
    f.corrupt = {{5 * B + 1, 5 * B + 2}};
    f.corruptOnce = true;
    w.giveBackRanges = {{0, P}};
    const SearchSource sw = ed->addSource(QStringLiteral("ed2k://waiter"), w, QStringLiteral("waiter"));
    const SearchSource sf = ed->addSource(QStringLiteral("ed2k://first"), f, QStringLiteral("first"));
    const SearchSource ss = ed->addSource(QStringLiteral("ed2k://second"), sc, QStringLiteral("second"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show - Episode 125.bin"), sz, hashesOf(data, 2), {sw, sf, ss}));
    QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(id).value(QStringLiteral("unitFailures")).toInt() >= 1, 30000);
    const bool done = env.waitDone(id, 30000);
    const QVariantMap dbg = env.engine->debugInfo(id);
    qInfo("give-back whole holder: done %d; unit failures %d; status %s", int(done), dbg.value(QStringLiteral("unitFailures")).toInt(),
          qPrintable(env.info(id).statusText));
    QVERIFY2(done, "an isolated part kept from its partial holders for a whole holder that gives every request in it back");
    QCOMPARE(readFile(env.info(id).savePath), data);
}


QTEST_GUILESS_MAIN(TstEngineAich)
#include "tst_engine_aich.moc"
