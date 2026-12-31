// SPDX-License-Identifier: GPL-3.0-or-later
// [ghost-618] issue 73 "Ghost downloads", and the owner's report: after a start, data is fetched for something that has no
// row in Transfers (files the user deleted come back in the incoming or the temporary folder). With the REAL BitTorrent
// plugin (libtorrent), offline on 127.0.0.1, a second node seeding the torrent, so that "fetched again" can really happen
// and is measured: the bytes the seed sent to the node under test, and the files on its disk.
//  - a folder torrent whose film was deleted before its row went (its subtitles still shared): it leaves with its row; a
//    note of 6.17 of such a torrent ends at the next start; nothing is fetched, a file of the user's at the film's name
//    is never written
//  - a torrent of a stream of an earlier run (its record below <incomplete>/Streams): restored at a start, it fetches
//    nothing, whether the plugin was told the stream folder before its records were read (as the program does) or later
#include <QtCore/QDirIterator>
#include <QtCore/QLoggingCategory>
#include <QtCore/QProcess>
#include <QtCore/QScopeGuard>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/torrent_info.hpp>

#include "bt_node.h"
#include "bt_plugin_impl.h"
#include "engine_env.h"
#include "mx/data_guard.h"
#include "torrent_files.h"

using namespace mx;
using namespace mx::etest;

namespace {

constexpr int kPiece = 64 * 1024;

void writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (f.open(QIODevice::WriteOnly))
        f.write(data);
}

QByteArray bytesOf(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray makeTorrent(const QString &folder)
{
    lt::create_torrent ct(mxtest::torrentFiles(QDir::toNativeSeparators(folder).toStdString()), kPiece, lt::create_torrent::v1_only);
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(QFileInfo(folder).absolutePath()).toStdString());
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    return QByteArray(out.data(), int(out.size()));
}

QList<SharedFile> sharedList(const QStringList &paths)
{
    QList<SharedFile> l;
    for (const QString &p : paths) {
        SharedFile s;
        s.path = p;
        s.name = QFileInfo(p).fileName();
        s.size = QFileInfo(p).size();
        s.mtime = QFileInfo(p).lastModified();
        l << s;
    }
    return l;
}

// node A seeds a folder "Film" with a film (big) and its subtitles (small)
struct Swarm {
    QString id, torrentFile;
    QByteArray torrent;
    QByteArray film, subs;
};

Swarm makeSwarm(Env &env, BtNode &a, bool withEmpty = false)
{
    Swarm s;
    const QString folder = env.root + QStringLiteral("/seed/Film");
    s.film = randomBytes(4 * 1024 * 1024 + 4321, 73);
    s.subs = randomBytes(300 * 1024 + 17, 74);
    writeFile(folder + QStringLiteral("/film.bin"), s.film);
    writeFile(folder + QStringLiteral("/subs.bin"), s.subs);
    if (withEmpty)   // [ghost-618] r2 an empty file of the torrent (an .nfo left empty)
        writeFile(folder + QStringLiteral("/empty.nfo"), QByteArray());
    s.torrent = makeTorrent(folder);
    s.torrentFile = env.root + QStringLiteral("/torrents/film.torrent");
    writeFile(s.torrentFile, s.torrent);
    QString err;
    s.id = a.be->addTorrent(QString(), s.torrent, env.root + QStringLiteral("/seed"), false, {}, &err);
    if (s.id.isEmpty())
        qWarning("seed node: %s", qPrintable(err));
    if (!QTest::qWaitFor([&] { return a.be->snapshot(s.id).finished; }, 60000))
        qWarning("the seed did not check its torrent");
    return s;
}

QString fileOn(BtNode &n, const Swarm &s, const QString &name)
{
    const TorrentSnapshot sn = n.be->snapshot(s.id);
    for (const TorrentFile &f : sn.files)
        if (QDir::fromNativeSeparators(f.path).endsWith(QLatin1Char('/') + name))
            return QDir::cleanPath(QDir(sn.savePath).filePath(QDir::fromNativeSeparators(f.path)));
    return QString();
}

// what node A has sent of the torrent so far (payload, all time)
qint64 sentBy(BtNode &a, const Swarm &s) { return a.be->snapshot(s.id).uploadedBytes; }

// for `ms`, node b is told of node a as a peer every second; true when a sent b nothing meanwhile (and b's torrent got
// nothing on its disk: done stays what it was)
bool fetchesNothing(BtNode &a, BtNode &b, const Swarm &s, int ms, QString *why)
{
    const qint64 before = sentBy(a, s);
    const qint64 doneBefore = b.be->snapshot(s.id).totalDone;
    QElapsedTimer t;
    t.start();
    int tick = 0;
    while (t.elapsed() < ms) {
        if (tick++ % 10 == 0 && b.be->torrents().contains(s.id))
            b.ctl->addPeer(s.id, a.endpoint());
        QTest::qWait(100);
        if (sentBy(a, s) > before) {
            *why = QStringLiteral("the seed sent %1 bytes to the node").arg(sentBy(a, s) - before);
            return false;
        }
    }
    const qint64 doneAfter = b.be->snapshot(s.id).totalDone;
    if (doneAfter > doneBefore) {
        *why = QStringLiteral("the torrent got %1 bytes").arg(doneAfter - doneBefore);
        return false;
    }
    return true;
}

// every file below `dir` with bytes in it
QStringList filesWithBytes(const QString &dir)
{
    QStringList out;
    QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        if (QFileInfo(p).size() > 0)
            out << p;
    }
    return out;
}

// [ghost-618] r5 a damaged record (zeroed, as a disk that had not written it) and one piece of the film that differs on
// the disk (zeroed by a disk that lied): only the full check of a damaged record finds it
bool damageRecordAndFilm(const QString &profile, const QString &id, const QString &film)
{
    QFile f(film);
    const QDateTime mtime = QFileInfo(film).lastModified();
    if (!f.open(QIODevice::ReadWrite) || !f.seek(100) || f.write(QByteArray(64, '\0')) != 64)
        return false;
    f.close();
    if (!f.open(QIODevice::ReadWrite) || !f.setFileTime(mtime, QFileDevice::FileModificationTime))   // (the disk lied: its time as it was)
        return false;
    f.close();
    QFile rf(profile + QStringLiteral("/bt/torrents/") + id + QStringLiteral(".json"));
    if (!rf.open(QIODevice::ReadOnly))
        return false;
    const qint64 size = rf.size();
    rf.close();
    if (!rf.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return rf.write(QByteArray(int(size), '\0')) == size;
}

// [ghost-618] r5 restored and checked in full: its files known, not verifying, the damaged piece missing
bool restoredAndChecked(BtNode &b, const Swarm &s, int ms)
{
    return QTest::qWaitFor([&] {
        const TorrentSnapshot x = b.be->snapshot(s.id);
        return x.files.size() >= 2 && x.state != TransferState::Verifying && x.state != TransferState::Queued && x.totalDone > 0
               && x.totalDone < qint64(s.film.size() + s.subs.size());
    }, ms);
}

// [ghost-618] r5 node b gives what it has: a node C that knows only b gets bytes of the torrent from it
bool seedsWhatItHas(Env &env, BtNode &b, const Swarm &s, QString *why)
{
    BtNode c(env.root + QStringLiteral("/nodeC"));
    if (!c.start()) {
        *why = QStringLiteral("node C did not start");
        return false;
    }
    QString err;
    const QString id = c.be->addTorrent(QString(), s.torrent, env.root + QStringLiteral("/incomingC"), false, {}, &err);
    if (id != s.id) {
        *why = QStringLiteral("node C: %1").arg(err);
        return false;
    }
    int tick = 0;
    const bool got = QTest::qWaitFor([&] {
        if (tick++ % 20 == 0) c.ctl->addPeer(s.id, b.endpoint());
        return c.be->snapshot(s.id).totalDone > 0;
    }, 30000);
    if (!got)
        *why = QStringLiteral("node C got nothing from it");
    return got;
}

// [ghost-618] r2 the stream folder, as the engine names it (<incomplete>/Streams)
QString streamsOf(const Env &env) { return env.root + QStringLiteral("/incomplete/Streams"); }

// [ghost-618] r2 the program's order (RealCore::start): the plugin knows the stream folder before its start
// (StreamService::tellCacheFolder, before the plugins: BtNode's streamDir), the engine starts (its reconcile tells the
// rows and lets a row's torrent under Streams go), THEN the stream service starts and tells the folder again
// (StreamService::start). Every start of the rows here goes this way, so none misses a call of the program
void upAsTheProgram(Env &env, BtNode &b)
{
    env.engineUp(b.be, b.plugin.get());
    b.be->setStreamCacheDir(streamsOf(env));
}

void restart(Env &env, std::unique_ptr<BtNode> &b, const QString &profile)
{
    env.engineDown(true);
    b.reset();
    b = std::make_unique<BtNode>(profile, false, nullptr, streamsOf(env));
    QVERIFY(b->start());
    upAsTheProgram(env, *b);
}

} // namespace

class TstEngineGhost : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { qputenv("MX_PORT_MAPPING", "0"); }
    void rowlessWithoutItsFilm_data();
    void rowlessWithoutItsFilm();
    void streamOfEarlierRun_data();
    void streamOfEarlierRun();
    void keptStreamGoesOn();
    void keptStreamAfterStreamServiceStart_data();
    void keptStreamAfterStreamServiceStart();   // [ghostrev-618]
    void extrasUnticked_data();
    void extrasUnticked();
    void guardPartFileRowTakenAway();
    void guardTorrentRowTakenAway();
    void guardHoldUndone_data();
    void guardHoldUndone();
    void guardLateBlockNotWritten();   // [ghost-618] r2
    void guardHoldAtOnceGivesBack();   // [ghost-618] r2
    void guardReleaseKeepsUserPause(); // [ghostrev-618]
    void guardPauseNotSavedAsUsers();  // [ghostrev2-618] taken in r4
    void guardRemovalLate();           // [ghost-618] r6 the removal reaches the worker late: no ghost line, nothing more fetched
    void guardDamagedRecord_data();
    void guardDamagedRecord();         // [ghost-618] r5 two owners of upload only: the guard's hold, a damaged record's
    void damagedRecordRowless_data();
    void damagedRecordRowless();       // [ghost-618] r5 a seed without its row whose record is damaged, and its twin with a row
    void guardManyRows();              // [ghost-618] r2
    void guardEndgameChild();          // [ghostrev-618] run by guardEndgameDoesNotHang in a child process
    void guardEndgameDoesNotHang_data();
    void guardEndgameDoesNotHang();    // [ghostrev-618]
    void guardStartWindow_data();
    void guardStartWindow();
    void guardDoesNotSlow_data();
    void guardDoesNotSlow();
};

void TstEngineGhost::rowlessWithoutItsFilm_data()
{
    QTest::addColumn<int>("kind");
    QTest::newRow("row removed after the film was deleted") << 0;
    QTest::newRow("a note of 6.17 without the film") << 1;
    QTest::newRow("a note of 6.17, a file of the user's at the film's name") << 2;
    QTest::newRow("its empty file deleted while the program was closed") << 3;
}

// a folder torrent (a film and its subtitles), finished and shared. 0: the film deleted in Explorer while its row was
// still there, and the row removed before the library saw it (its list still named the film): 6.17 let the torrent go
// on without its row for the subtitles only, with the film still wanted; now it leaves with its row. 1, 2: the note 6.17
// wrote then (the subtitles only), the film gone (2: a file of the user's of the same size at its name). At the next
// start libtorrent finds the film missing (its resume data rejected, a full check): 6.17 fetched it again into incoming
// with no row anywhere (1), or gave the user's file to peers as the torrent's (2). Now nothing is fetched, the torrent
// ends, the user's file is never written. 3: the torrent has an empty file too (never in the library's list), deleted
// while the program was closed: libtorrent made it again in the folder at the add (and at every full check). Now the
// torrent ends before its add, nothing comes back
void TstEngineGhost::rowlessWithoutItsFilm()
{
    QFETCH(int, kind);
    Env env(QStringLiteral("ghost-rowless-%1").arg(kind));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, kind == 3);
    QVERIFY(!s.id.isEmpty());
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    upAsTheProgram(env, *b);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};

    DownloadRequest r;
    r.uri = s.torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(s.id).id.isEmpty(); }, 10000));
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0)
            b->ctl->addPeer(s.id, a.endpoint());
        return env.info(id).state == TransferState::Completed;
    }, 120000));
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo(fileOn(*b, s, QStringLiteral("subs.bin"))).size() == s.subs.size(); }, 30000));
    const QString film = fileOn(*b, s, QStringLiteral("film.bin")), subs = fileOn(*b, s, QStringLiteral("subs.bin"));
    const QString empty = kind == 3 ? fileOn(*b, s, QStringLiteral("empty.nfo")) : QString();
    QCOMPARE(bytesOf(film), s.film);
    if (kind == 3)
        QVERIFY2(QFileInfo(empty).isFile(), qPrintable(empty));
    b->plugin->setSharedFiles(sharedList({film, subs}));
    QTest::qWait(1500);   // the list taken (its paths are looked at off the window's thread)

    const QByteArray mine = randomBytes(s.film.size(), 999);   // the same size: libtorrent takes it as the torrent's file
    if (kind == 0) {
        QVERIFY(QFile::remove(film));   // libtorrent does not notice it while it seeds
        env.engine->removeDownload(id, FileRemoval::Keep);
        QVERIFY(env.engine->downloads().isEmpty());
        QVERIFY2(QTest::qWaitFor([&] { return !b->be->torrents().contains(s.id); }, 15000), "it went on without its row");
        b->plugin->setSharedFiles(sharedList({subs}));
    } else if (kind == 3) {
        env.engine->removeDownload(id, FileRemoval::Keep);
        QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(s.id).noRow; }, 10000));
        QTest::qWait(1500);   // its note on the disk
        env.engineDown(true);
        b.reset();
        QVERIFY(QFile::remove(empty));
        b = std::make_unique<BtNode>(profile);
        QVERIFY(b->start());
        upAsTheProgram(env, *b);
        b->plugin->setSharedFiles(sharedList({film, subs}));   // every file it covers is shared: 6.17 added it now
        QString why;
        QVERIFY2(fetchesNothing(a, *b, s, 5000, &why), qPrintable(why));
        QVERIFY2(!QFileInfo::exists(empty), "the deleted empty file is back");
        QVERIFY2(!b->be->torrents().contains(s.id), "a torrent without its row whose empty file is not there is still there");
    } else {
        env.engine->removeDownload(id, FileRemoval::Keep);
        QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(s.id).noRow; }, 10000));
        QTest::qWait(1500);   // its note on the disk
        env.engineDown(true);
        b.reset();
        // the note as 6.17 wrote it when the film was not on the disk: the subtitles only
        const QString notes = profile + QStringLiteral("/bt/torrents/rowless.json");
        QJsonObject all = QJsonDocument::fromJson(bytesOf(notes)).object();
        QJsonObject torrents = all.value(QStringLiteral("torrents")).toObject();
        QJsonObject entry = torrents.value(s.id).toObject();
        QJsonArray files, kept;
        files = entry.value(QStringLiteral("files")).toArray();
        for (const QJsonValue &v : std::as_const(files))
            if (!v.toObject().value(QStringLiteral("path")).toString().endsWith(QLatin1String("film.bin")))
                kept.append(v);
        QCOMPARE(kept.size(), 1);
        entry.insert(QStringLiteral("files"), kept);
        torrents.insert(s.id, entry);
        all.insert(QStringLiteral("torrents"), torrents);
        writeFile(notes, QJsonDocument(all).toJson(QJsonDocument::Compact));
        QVERIFY(QFile::remove(film));
        if (kind == 2)
            writeFile(film, mine);
        b = std::make_unique<BtNode>(profile);
        QVERIFY(b->start());
        upAsTheProgram(env, *b);
    }
    // a part file no download has (an earlier version's): the start's audit counts and names it, it stays
    const QString leftPart = env.root + QStringLiteral("/incomplete/d0123456789abcdef.part");
    writeFile(leftPart, QByteArray(1000, 'x'));
    restart(env, b, profile);
    QVERIFY(env.engine->downloads().isEmpty());
    const QString audit = env.engine->startAudit();
    QVERIFY2(audit.contains(QLatin1String("seeded without a row 0 ")) && audit.contains(QLatin1String("none of these 0;"))
                 && audit.contains(QLatin1String("part files no download has 1 (1000 bytes)")),
             qPrintable(audit));
    QCOMPARE(QFileInfo(leftPart).size(), qint64(1000));
    b->plugin->setSharedFiles(sharedList(kind >= 2 ? QStringList{subs, film} : QStringList{subs}));
    QString why;
    QVERIFY2(fetchesNothing(a, *b, s, 15000, &why), qPrintable(why));
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY2(!b->be->torrents().contains(s.id), "a torrent without its row that wants a file it does not have is still there");
    if (kind == 3) {
        QCOMPARE(bytesOf(film), s.film);
        QVERIFY2(!QFileInfo::exists(empty), "the deleted empty file is back");
    } else if (kind == 2)
        QCOMPARE(bytesOf(film), mine);   // never written into
    else
        QVERIFY2(!QFileInfo::exists(film), "the deleted film is back");
    QCOMPARE(bytesOf(subs), s.subs);   // its files stay
}

void TstEngineGhost::streamOfEarlierRun_data()
{
    QTest::addColumn<bool>("toldFirst");
    QTest::newRow("told the folder before its records are read") << true;
    QTest::newRow("told the folder after the start") << false;
}

// a stream's torrent whose record a stop left (the stream service removes it later in the next run, after the library's
// first scan): restored at a start, it must fetch nothing before a player asks for pieces. Before, it was restricted
// only when the plugin knew the stream folder at its add alert, which the program told it after the start of the
// networks: it fetched the whole torrent into <incomplete>/Streams with no row anywhere
void TstEngineGhost::streamOfEarlierRun()
{
    QFETCH(bool, toldFirst);
    Env env(QStringLiteral("ghost-stream-%1").arg(toldFirst));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a);
    QVERIFY(!s.id.isEmpty());
    const QString streams = env.root + QStringLiteral("/incomplete/Streams");
    const QString cache = streams + QStringLiteral("/1735480000000-abcdef01");
    QDir().mkpath(cache);
    const QString profile = env.root + QStringLiteral("/nodeB");
    QString err;
    {
        BtNode b(profile);
        b.be->setStreamCacheDir(streams);   // (as the stream service does at its start)
        QVERIFY(b.start());
        QCOMPARE(b.be->addTorrent(QString(), s.torrent, cache, false, {}, &err), s.id);
        QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(s.id).hasMetadata; }, 10000));
        QString why;
        // a stream fetches only what players read. Told late: the seed is not named in this run (the restored torrent
        // would know it from its resume data and have everything within a second on the loopback, before the tell)
        if (toldFirst)
            QVERIFY2(fetchesNothing(a, b, s, 3000, &why), qPrintable(why));
        else
            QTest::qWait(1500);
    }
    QVERIFY(filesWithBytes(cache).isEmpty());
    // the next start: the record is read in the plugin's init()
    BtNode b(profile, false, nullptr, toldFirst ? streams : QString());
    QVERIFY(b.start());
    QVERIFY(b.be->torrents().contains(s.id));
    QString why;
    if (!toldFirst) {
        // the folder told after the start (an older order, a folder changed): from then on nothing is fetched
        QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(s.id).hasMetadata; }, 10000));
        QTest::qWait(500);
        b.be->setStreamCacheDir(streams);
        QTest::qWait(500);
    }
    QVERIFY2(fetchesNothing(a, b, s, 12000, &why), qPrintable(why));
    QVERIFY2(filesWithBytes(cache).isEmpty(), qPrintable(filesWithBytes(cache).join(QLatin1Char(' '))));
}

// a row whose torrent is below <incomplete>/Streams (a stream kept as a download fetches the rest there): at the next
// start the backend holds the torrent at nothing from its add on (it cannot tell it from a stream's), and the row's
// start lets it fetch what the row wants: it completes
void TstEngineGhost::keptStreamGoesOn()
{
    Env env(QStringLiteral("ghost-kept-stream"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a);
    QVERIFY(!s.id.isEmpty());
    a.be->pauseTorrent(s.id);   // nothing before the restart
    const QString streams = env.root + QStringLiteral("/incomplete/Streams");
    const QString cache = streams + QStringLiteral("/d0123456789abcdef");
    QDir().mkpath(cache);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    upAsTheProgram(env, *b);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = s.torrentFile;
    r.saveDir = cache;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(s.id).hasMetadata; }, 10000));
    QVERIFY(QDir::cleanPath(b->be->snapshot(s.id).savePath).startsWith(cache));
    QTest::qWait(1000);
    env.engineDown(true);
    b.reset();
    b = std::make_unique<BtNode>(profile, false, nullptr, streams);   // told first, as the program does
    QVERIFY(b->start());
    upAsTheProgram(env, *b);
    QVERIFY(!env.engine->downloads().isEmpty());
    a.be->resumeTorrent(s.id);
    int tick = 0;
    QVERIFY2(QTest::qWaitFor([&] {
                 if (tick++ % 100 == 0)
                     b->ctl->addPeer(s.id, a.endpoint());
                 return env.info(id).state == TransferState::Completed;
             }, 120000),
             qPrintable(QString(env.info(id).statusText)));
}

void TstEngineGhost::keptStreamAfterStreamServiceStart_data()
{
    QTest::addColumn<bool>("serviceFirst");
    QTest::newRow("the stream service after the engine (the program's order)") << false;
    QTest::newRow("the stream service before the rows are told") << true;
}

// [ghostrev-618] review of S: keptStreamGoesOn with the program's last step. RealCore::start() runs m_engine->start()
// (reconcileTorrents lets a row's torrent under Streams go: setStreamPieces(id, {}, false, 0), which leaves streamOn
// false) and THEN m_streams->start(), which calls TorrentBackend::setStreamCacheDir(root) again (StreamService::start).
// The worker restricted every torrent below the folder whose streamOn was false: the kept stream's torrent was held at
// nothing again, its row never completed. [ghost-618] r2: one fact decides, whether a row names the torrent; in either
// order of the calls it completes
void TstEngineGhost::keptStreamAfterStreamServiceStart()
{
    QFETCH(bool, serviceFirst);
    Env env(QStringLiteral("ghostrev-kept-stream-%1").arg(int(serviceFirst)));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a);
    QVERIFY(!s.id.isEmpty());
    a.be->pauseTorrent(s.id);   // nothing before the restart
    const QString streams = streamsOf(env);
    const QString cache = streams + QStringLiteral("/d0123456789abcdef");
    QDir().mkpath(cache);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile, false, nullptr, streams);
    QVERIFY(b->start());
    upAsTheProgram(env, *b);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = s.torrentFile;
    r.saveDir = cache;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(s.id).hasMetadata; }, 10000));
    QTest::qWait(1000);
    env.engineDown(true);
    b.reset();
    b = std::make_unique<BtNode>(profile, false, nullptr, streams);   // told first, as the program does
    QVERIFY(b->start());
    if (serviceFirst) {
        b->be->setStreamCacheDir(streams);   // the stream service's call before the engine's start and its tell
        b->be->setStreamCacheDir(streams);   // twice: nothing changes
        env.engineUp(b->be, b->plugin.get());
    } else {
        upAsTheProgram(env, *b);
        b->be->setStreamCacheDir(streams);   // again after the tells: nothing changes
    }
    QVERIFY(!env.engine->downloads().isEmpty());
    a.be->resumeTorrent(s.id);
    int tick = 0;
    const bool done = QTest::qWaitFor([&] {
        if (tick++ % 100 == 0)
            b->ctl->addPeer(s.id, a.endpoint());
        return env.info(id).state == TransferState::Completed;
    }, 90000);
    if (!done)
        qInfo("the kept stream's row: %s, %lld of %lld", qPrintable(QString(env.info(id).statusText)), b->be->snapshot(s.id).totalDone,
              b->be->snapshot(s.id).totalSize);
    QVERIFY(done);
}

void TstEngineGhost::extrasUnticked_data()
{
    QTest::addColumn<bool>("seedLibrary");
    QTest::addColumn<bool>("clear");
    QTest::addColumn<bool>("deletedFirst");
    QTest::addColumn<bool>("listed");   // the library's list still names the deleted extras when the row goes (not rescanned)
    QTest::newRow("removed") << false << false << false << false;
    QTest::newRow("removed, library seeded") << true << false << false << false;
    QTest::newRow("Clear Complete") << false << true << false << false;
    QTest::newRow("Clear Complete, library seeded") << true << true << false << false;
    QTest::newRow("deleted, then unticked, removed, library seeded") << true << false << true << false;
    QTest::newRow("deleted, then unticked, Clear Complete, library seeded") << true << true << true << false;
    QTest::newRow("still listed, removed") << false << false << false << true;
    QTest::newRow("still listed, removed, library seeded") << true << false << false << true;
    QTest::newRow("still listed, Clear Complete, library seeded") << true << true << false << true;
    QTest::newRow("still listed, deleted, then unticked, removed, library seeded") << true << false << true << true;
}

// issue 73, the reporter's case of 6.17: a torrent of a main file and extras, all downloaded; two extras unticked and
// deleted; the row removed (or Clear Complete) with the rest shared, bt/seedLibrary on or off. After a restart, with a
// node that has everything: nothing is fetched, the extras do not come back, their ticks are what they were
void TstEngineGhost::extrasUnticked()
{
    QFETCH(bool, seedLibrary);
    QFETCH(bool, clear);
    QFETCH(bool, deletedFirst);
    QFETCH(bool, listed);
    Env env(QStringLiteral("ghost-extras-%1%2%3%4").arg(QString::number(int(seedLibrary)), QString::number(int(clear)), QString::number(int(deletedFirst)),
                                                     QString::number(int(listed))));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const QString folder = env.root + QStringLiteral("/seed/Pack");
    QStringList names{QStringLiteral("main.bin")};
    QList<QByteArray> data{randomBytes(3 * 1024 * 1024 + 99, 80)};
    for (int i = 1; i <= 4; ++i) {
        names << QStringLiteral("extra%1.bin").arg(i);
        data << randomBytes(200 * 1024 + 4099 * i, 80 + i);
    }
    for (int i = 0; i < names.size(); ++i)
        writeFile(folder + QLatin1Char('/') + names.at(i), data.at(i));
    Swarm s;
    s.torrent = makeTorrent(folder);
    s.torrentFile = env.root + QStringLiteral("/torrents/pack.torrent");
    writeFile(s.torrentFile, s.torrent);
    QString err;
    s.id = a.be->addTorrent(QString(), s.torrent, env.root + QStringLiteral("/seed"), false, {}, &err);
    QVERIFY2(!s.id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.be->snapshot(s.id).finished; }, 60000));

    const QString profile = env.root + QStringLiteral("/nodeB");
    auto node = [&] {
        auto n = std::make_unique<BtNode>(profile);
        n->settings.setValue(QString(keys::bt::SeedLibrary), seedLibrary);
        return n;
    };
    auto b = node();
    QVERIFY(b->start());
    upAsTheProgram(env, *b);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = s.torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(s.id).id.isEmpty(); }, 10000));
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0)
            b->ctl->addPeer(s.id, a.endpoint());
        return env.info(id).state == TransferState::Completed;
    }, 120000));
    QStringList paths;
    QList<int> index;
    for (const QString &n : std::as_const(names))
        paths << fileOn(*b, s, n);
    {
        const TorrentSnapshot sn = b->be->snapshot(s.id);
        for (const QString &n : std::as_const(names))
            for (int i = 0; i < sn.files.size(); ++i)
                if (QDir::fromNativeSeparators(sn.files.at(i).path).endsWith(QLatin1Char('/') + n))
                    index << i;
    }
    QCOMPARE(index.size(), names.size());
    for (int i = 0; i < names.size(); ++i)
        QVERIFY2(QTest::qWaitFor([&] { return bytesOf(paths.at(i)) == data.at(i); }, 30000), qPrintable(names.at(i)));
    const QList<SharedFile> asListed = sharedList(paths);   // (the library's entries, read while every file was there)
    // extras 3 and 4 unticked, then deleted (OctoMX may have taken them away itself); or deleted in the file manager first
    if (deletedFirst) {
        QVERIFY(QFile::remove(paths.at(3)));
        QVERIFY(QFile::remove(paths.at(4)));
    }
    env.engine->setWantedFiles(id, {index.at(0), index.at(1), index.at(2)});
    QVERIFY(QTest::qWaitFor([&] {
        const TorrentSnapshot sn = b->be->snapshot(s.id);
        return sn.files.size() == names.size() && sn.files.at(index.at(3)).priority == 0 && sn.files.at(index.at(4)).priority == 0
               && !sn.dropRunning;
    }, 30000));
    QTest::qWait(2000);
    QFile::remove(paths.at(3));
    QFile::remove(paths.at(4));
    const QStringList kept{paths.at(0), paths.at(1), paths.at(2)};
    b->plugin->setSharedFiles(listed ? asListed : sharedList(kept));
    QTest::qWait(1500);
    if (clear)
        env.engine->clearCompleted();
    else
        env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(QTest::qWaitFor([&] { return env.engine->downloads().isEmpty(); }, 10000));
    QString why;
    QVERIFY2(fetchesNothing(a, *b, s, 8000, &why), qPrintable(QStringLiteral("in the same run: ") + why));
    const bool rowless = b->be->torrents().contains(s.id) && b->be->snapshot(s.id).noRow;

    env.engineDown(true);
    b.reset();
    b = node();
    QVERIFY(b->start());
    upAsTheProgram(env, *b);
    b->plugin->setSharedFiles(sharedList(kept));
    QVERIFY2(fetchesNothing(a, *b, s, 15000, &why), qPrintable(why));
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY2(!QFileInfo::exists(paths.at(3)) && !QFileInfo::exists(paths.at(4)), "an unticked extra is back");
    for (int i = 0; i < 3; ++i)
        QCOMPARE(bytesOf(paths.at(i)), data.at(i));
    if (rowless && b->be->torrents().contains(s.id)) {   // its ticks are those of its row
        const TorrentSnapshot sn = b->be->snapshot(s.id);
        QVERIFY(sn.noRow);
        QCOMPARE(sn.files.size(), names.size());
        QCOMPARE(sn.files.at(index.at(3)).priority, 0);
        QCOMPARE(sn.files.at(index.at(4)).priority, 0);
    }
    qInfo("the torrent went on without its row: %s; after the restart it is there: %s", rowless ? "yes" : "no",
          b->be->torrents().contains(s.id) ? "yes" : "no");
}

// ---------------------------------------------------------------------------------------- the guard (mx/data_guard.h)

namespace {
int guardLines(const QString &part)
{
    int n = 0;
    for (const QString &l : dataguard::linesThisRun())
        if (l.contains(part))
            ++n;
    return n;
}

qint64 servedBy(TestPlugin *p)
{
    qint64 n = 0;
    for (const auto &st : p->stats)
        n += st->served;
    return n;
}

// node A seeds one big file
Swarm bigSwarm(Env &env, BtNode &a, qint64 size)
{
    Swarm s;
    const QString folder = env.root + QStringLiteral("/seed/Big");
    s.film = randomBytes(size, 91);
    writeFile(folder + QStringLiteral("/big.bin"), s.film);
    s.torrent = makeTorrent(folder);
    s.torrentFile = env.root + QStringLiteral("/torrents/big.torrent");
    writeFile(s.torrentFile, s.torrent);
    QString err;
    s.id = a.be->addTorrent(QString(), s.torrent, env.root + QStringLiteral("/seed"), false, {}, &err);
    if (!QTest::qWaitFor([&] { return a.be->snapshot(s.id).finished; }, 120000))
        qWarning("the seed did not check its torrent");
    return s;
}
} // namespace

// a part file's download (an eD2k source on the loopback of the test plugin) whose row goes from the engine's list under
// it (not Remove: that stops it): nothing more is asked or written within a second, one line says so; the row back: on
void TstEngineGhost::guardPartFileRowTakenAway()
{
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-guard-part"));
    TestPlugin *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(6 * 1024 * 1024 + 77, 515);
    SourceConfig cfg;
    cfg.data = data;
    cfg.bytesPerSec = 1 << 20;
    cfg.chunk = 16 * 1024;
    const SearchSource src = ed->addSource(QStringLiteral("ed2k://alice"), cfg, QStringLiteral("alice"));
    env.engineUp();
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.name = QStringLiteral("Guarded Sample.bin");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {src};
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return servedBy(ed) > (1 << 20); }, 30000));
    env.engine->testDropRowUnderneath(id);
    QVERIFY2(QTest::qWaitFor([&] { return guardLines(QStringLiteral("part file without a row")) > 0; }, 3000), "no line of the guard");
    QTest::qWait(1000);
    const qint64 base = servedBy(ed);
    QTest::qWait(4000);
    QCOMPARE(servedBy(ed), base);   // nothing more was sent for it (nothing asked)
    QCOMPARE(guardLines(QStringLiteral("part file without a row")), 1);
    const QStringList lines = dataguard::linesThisRun();
    qInfo("%s", qPrintable(lines.value(0)));
    QVERIFY(lines.value(0).contains(QStringLiteral("blocked: data for something that is not in Transfers: eD2k, part file without a row, ") + id.left(8)));
    env.engine->testPutRowBack(id);
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).state == TransferState::Completed; }, 60000), "the row back: it did not go on");
    QVERIFY(dataguard::reportText().contains(QStringLiteral("blocks in the last 7 days")));
}

// a torrent's download whose row goes from the engine's list under it: the next rows tell does not name it, the worker
// holds it upload only (paused: it is not complete) within about two seconds, one line; the row back: it completes
void TstEngineGhost::guardTorrentRowTakenAway()
{
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-guard-bt"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = bigSwarm(env, a, 16 * 1024 * 1024 + 5);
    QVERIFY(!s.id.isEmpty());
    BtNode b(env.root + QStringLiteral("/nodeB"), true, nullptr, QString(), true);
    QVERIFY(b.start());
    b.ctl->setRateLimits(2 * 1024 * 1024, 0);
    upAsTheProgram(env, b);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = s.torrentFile;
    const QString id = env.engine->download(r);
    int tick = 0;
    QVERIFY2(QTest::qWaitFor([&] {
                 if (tick++ % 100 == 0 && b.be->torrents().contains(s.id)) b.ctl->addPeer(s.id, a.endpoint());
                 return b.be->snapshot(s.id).totalDone > 2 * 1024 * 1024;
             }, 60000), "a row's torrent did not fetch with the guard on");
    QCOMPARE(guardLines(s.id.left(8)), 0);   // a row's torrent is never held
    env.engine->testDropRowUnderneath(id);
    QElapsedTimer clock;
    clock.start();
    QVERIFY2(QTest::qWaitFor([&] { return guardLines(s.id.left(8)) > 0; }, 5000), "no line of the guard");
    qInfo("held %lld ms after the row went", clock.elapsed());
    QTest::qWait(1000);
    const qint64 base = b.be->snapshot(s.id).totalDone;
    QTest::qWait(4000);
    QCOMPARE(b.be->snapshot(s.id).totalDone, base);
    QVERIFY(b.be->snapshot(s.id).totalDone < s.film.size());
    QCOMPARE(guardLines(s.id.left(8)), 1);
    const QString line = dataguard::linesThisRun().value(0);
    qInfo("%s", qPrintable(line));
    QVERIFY(line.contains(QStringLiteral("BitTorrent, torrent without a row (added this run), ") + s.id.left(8)));
    QVERIFY(line.contains(QStringLiteral("done: paused, its files kept")));
    env.engine->testPutRowBack(id);
    QVERIFY2(QTest::qWaitFor([&] {
                 if (tick++ % 100 == 0) b.ctl->addPeer(s.id, a.endpoint());
                 return env.info(id).state == TransferState::Completed;
             }, 90000), "the row back: it did not go on");
}

void TstEngineGhost::guardHoldUndone_data()
{
    QTest::addColumn<bool>("userPaused");
    QTest::newRow("running") << false;
    QTest::newRow("paused by the user") << true;
}

// [ghost-618] r2 a hold of the guard (a positive judgment: a tell that does not name it) is undone in full by a later tell
// that names the torrent: upload mode, auto-managed and paused as before the hold (one the user paused stays paused),
// and its download completes
void TstEngineGhost::guardHoldUndone()
{
    QFETCH(bool, userPaused);
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-guard-undone-%1").arg(int(userPaused)));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = bigSwarm(env, a, 16 * 1024 * 1024 + 5);
    QVERIFY(!s.id.isEmpty());
    BtNode b(env.root + QStringLiteral("/nodeB"), true, nullptr, QString(), true);
    QVERIFY(b.start());
    b.ctl->setRateLimits(2 * 1024 * 1024, 0);
    upAsTheProgram(env, b);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const auto *impl = static_cast<mx::bt::BtPlugin *>(b.plugin.get());
    const quint64 mask = static_cast<std::uint64_t>(lt::torrent_flags::paused | lt::torrent_flags::auto_managed | lt::torrent_flags::upload_mode);
    const auto flags = [&] { return impl->flagsForTests(s.id) & mask; };
    DownloadRequest r;
    r.uri = s.torrentFile;
    const QString id = env.engine->download(r);
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0 && b.be->torrents().contains(s.id)) b.ctl->addPeer(s.id, a.endpoint());
        return b.be->snapshot(s.id).totalDone > 2 * 1024 * 1024;
    }, 60000));
    if (userPaused) {
        env.engine->pause(id);
        QVERIFY(QTest::qWaitFor([&] { return (flags() & static_cast<std::uint64_t>(lt::torrent_flags::paused)) && b.be->snapshot(s.id).paused; }, 10000));
    }
    QTest::qWait(500);
    const quint64 before = flags();
    QVERIFY(!(before & static_cast<std::uint64_t>(lt::torrent_flags::upload_mode)));
    env.engine->testDropRowUnderneath(id);
    QVERIFY2(QTest::qWaitFor([&] { return guardLines(s.id.left(8)) > 0; }, 5000), "no line of the guard");
    QVERIFY(QTest::qWaitFor([&] { return flags() & static_cast<std::uint64_t>(lt::torrent_flags::upload_mode); }, 5000));
    qInfo("flags before the hold %llx, held %llx", before, flags());
    env.engine->testPutRowBack(id);
    QVERIFY2(QTest::qWaitFor([&] { return flags() == before; }, 5000),
             qPrintable(QStringLiteral("before %1, after %2").arg(before, 0, 16).arg(flags(), 0, 16)));
    if (userPaused) {
        const qint64 done = b.be->snapshot(s.id).totalDone;
        QTest::qWait(3000);
        QCOMPARE(flags(), before);
        QVERIFY(b.be->snapshot(s.id).paused);
        QCOMPARE(b.be->snapshot(s.id).totalDone, done);
        env.engine->resume(id);
    }
    QVERIFY2(QTest::qWaitFor([&] {
                 if (tick++ % 100 == 0) b.ctl->addPeer(s.id, a.endpoint());
                 return env.info(id).state == TransferState::Completed;
             }, 90000), "the row back: it did not go on");
    QCOMPARE(bytesOf(fileOn(b, s, QStringLiteral("big.bin"))), s.film);
}

// [ghostrev-618] review: D3 (Download::issue returns without a request for a download the list does not hold) in the
// ENDGAME. Download::schedule() loops `while (s->reqs.size() < maxReq) { pickChunk(); issue(); }`: with nothing added to
// s->reqs, pickChunk's endgame branch (dup = inflight minus the slot's own) gives the same range again and again: the
// window thread never comes back. Here: a source that holds its requests and sends nothing (stalled: its requests are
// in flight for 60 s), a slow one that has done its own share and doubles the stalled one's ranges (endgame); the row
// goes from the list underneath (the state the guard is there to catch); the slow source's next block is dropped, its
// requests cancelled, schedule() runs. Run in a child process (a hang would end the test run). [ghost-618] r2: schedule()
// looks at the list once before any ask and the download goes quiet (its sources let go, nothing served after it); the
// row back, it completes. "three sources": a second slow source doubles the stalled one's ranges too
void TstEngineGhost::guardEndgameChild()
{
    if (!qEnvironmentVariableIsSet("MX_GHOSTREV_CHILD"))
        QSKIP("run by guardEndgameDoesNotHang in a child process");
    dataguard::resetForTest();
    Env env(QStringLiteral("ghostrev-endgame"));
    TestPlugin *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(768 * 1024 + 5, 616);
    SourceConfig stalls;
    stalls.data = data;
    stalls.stallAfterBytes = true;
    stalls.stallAt = 0;
    SourceConfig slow;
    slow.data = data;
    slow.bytesPerSec = 64 * 1024;
    slow.chunk = 16 * 1024;
    const SearchSource a = ed->addSource(QStringLiteral("ed2k://stalls"), stalls, QStringLiteral("stalls"));
    const SearchSource b = ed->addSource(QStringLiteral("ed2k://slow"), slow, QStringLiteral("slow"));
    const bool three = qEnvironmentVariableIntValue("MX_GHOSTREV_SOURCES") == 3;
    SourceConfig slow2 = slow;
    slow2.bytesPerSec = 48 * 1024;
    const SearchSource c = three ? ed->addSource(QStringLiteral("ed2k://slow2"), slow2, QStringLiteral("slow2")) : SearchSource();
    env.tuning.requestTimeoutMs = 300000;   // the stalled source keeps its requests (no timeout, no "slow" replacement)
    env.tuning.slowForMs = 300000;
    env.engineUp();
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.name = QStringLiteral("Sample Show.bin");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {a, b};
    if (three)
        r.sources << c;
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    const auto stat = [&](const QString &uri) -> std::shared_ptr<SourceStats> {
        for (const auto &st : ed->stats)
            if (st->uri == uri) return st;
        return nullptr;
    };
    // the slow source past its own share: everything it has not sent yet is in the stalled source's requests (its last
    // two: maxPending 2, none cancelled), and it doubles them (endgame)
    qint64 outstanding = 0, served = 0;
    QString seen;
    QVERIFY2(QTest::qWaitFor([&] {
                 const auto sa = stat(QStringLiteral("ed2k://stalls")), sb = stat(QStringLiteral("ed2k://slow"));
                 if (!sa || !sb || sa->requests.isEmpty() || sa->cancelCount > 0) return false;
                 outstanding = 0;
                 for (int i = qMax(0, int(sa->requests.size()) - 2); i < sa->requests.size(); ++i) outstanding += sa->requests.at(i).second;
                 served = sb->served;
                 if (three) {
                     const auto sc = stat(QStringLiteral("ed2k://slow2"));
                     if (!sc) return false;
                     served += sc->served;
                 }
                 seen.clear();
                 for (const auto &q : sa->requests) seen += QStringLiteral(" A%1+%2").arg(q.first).arg(q.second);
                 for (const auto &q : sb->requests) seen += QStringLiteral(" B%1+%2").arg(q.first).arg(q.second);
                 return served >= data.size() - outstanding + 32 * 1024;
             }, 60000), qPrintable(QStringLiteral("outstanding %1, sent %2:%3").arg(outstanding).arg(served).arg(seen)));
    printf("ENDGAME: the stalled source holds %lld bytes, the slow one sent %lld of %lld;%s; the row goes\n", outstanding, served,
           qint64(data.size()), qPrintable(seen));
    fflush(stdout);
    const auto servedAll = [&] {
        qint64 n = 0;
        for (const auto &st : ed->stats)
            n += st->served;
        return n;
    };
    env.engine->testDropRowUnderneath(id);
    QTest::qWait(2000);
    const qint64 quietFrom = servedAll();
    QTest::qWait(18000);   // past the cancel grace of 15 s
    printf("ALIVE after the drop: %d guard lines, %lld bytes served after it went quiet\n", guardLines(QStringLiteral("part file without a row")),
           servedAll() - quietFrom);
    fflush(stdout);
    QCOMPARE(servedAll(), quietFrom);   // quiet: nothing asked, nothing served
    QVERIFY(guardLines(QStringLiteral("part file without a row")) >= 1);
    env.engine->testPutRowBack(id);
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).state == TransferState::Completed; }, 90000), "the row back: it did not complete");
    printf("COMPLETED after the row came back\n");
    fflush(stdout);
}

void TstEngineGhost::guardEndgameDoesNotHang_data()
{
    QTest::addColumn<int>("sources");
    QTest::newRow("two sources") << 2;
    QTest::newRow("three sources") << 3;
}

void TstEngineGhost::guardEndgameDoesNotHang()
{
    QFETCH(int, sources);
    QProcess p;
    QProcessEnvironment pe = QProcessEnvironment::systemEnvironment();
    pe.insert(QStringLiteral("MX_GHOSTREV_CHILD"), QStringLiteral("1"));
    pe.insert(QStringLiteral("MX_GHOSTREV_SOURCES"), QString::number(sources));
    p.setProcessEnvironment(pe);
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start(QCoreApplication::applicationFilePath(), {QStringLiteral("guardEndgameChild")});
    QVERIFY(p.waitForStarted());
    const bool ended = p.waitForFinished(240000);
    if (!ended) {
        p.kill();
        p.waitForFinished(10000);
    }
    const QString out = QString::fromLocal8Bit(p.readAll());
    for (const QString &l : out.split(QLatin1Char('\n')))
        if (l.startsWith(QLatin1String("ENDGAME")) || l.startsWith(QLatin1String("ALIVE")) || l.startsWith(QLatin1String("COMPLETED"))
            || l.contains(QLatin1String("FAIL")))
            qInfo("child: %s", qPrintable(l));
    QVERIFY2(out.contains(QLatin1String("ENDGAME:")), "the child did not reach the endgame");
    QVERIFY2(ended && out.contains(QLatin1String("ALIVE")), "the child's window thread did not come back after the drop");
    QVERIFY2(out.contains(QLatin1String("COMPLETED")), "the row back: the child's download did not complete");
    QCOMPARE(p.exitCode(), 0);
}

// [ghostrev-618] review: guardRelease() resumes what guardHold() paused (t.guard.paused) without looking whether
// someone paused it since. A torrent judged without a row (a tell after its add that did not name it, settled 1 s),
// then paused by its row (the user's Pause, the engine's pauseTorrent), then named by a tell: it must stay paused.
// (Green here: the pause of a torrent whose names are not decided is kept by the names step, iss-12; kept as a guard)
void TstEngineGhost::guardReleaseKeepsUserPause()
{
    dataguard::resetForTest();
    Env env(QStringLiteral("ghostrev-release-pause"));
    const QString folder = env.root + QStringLiteral("/seed/Film");
    writeFile(folder + QStringLiteral("/film.bin"), randomBytes(512 * 1024 + 9, 618));
    const QByteArray torrent = makeTorrent(folder);
    BtNode b(env.root + QStringLiteral("/nodeB"), false, nullptr, QString(), true);
    QVERIFY(b.start());
    b.be->torrentsWithRows({});
    QString err;
    const QString id = b.be->addTorrent(QString(), torrent, env.root + QStringLiteral("/incoming"), false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    b.be->torrentsWithRows({QString(40, QLatin1Char('5'))});   // a tell after its add that does not name it
    QVERIFY2(QTest::qWaitFor([&] { return guardLines(id.left(8)) > 0; }, 10000), "not judged");
    // [ghost-618] r4 the guard's pause is in libtorrent's flags; the snapshot shows the torrent as it was (not the user's pause)
    const auto *impl = static_cast<mx::bt::BtPlugin *>(b.plugin.get());
    QVERIFY(QTest::qWaitFor([&] { return (impl->flagsForTests(id) & static_cast<std::uint64_t>(lt::torrent_flags::paused)) != 0; }, 5000));
    b.be->pauseTorrent(id);   // its row pauses it (Pause)
    QTest::qWait(500);
    b.be->torrentsWithRows({id});   // the tell names it
    QTest::qWait(3000);
    QVERIFY2(b.be->snapshot(id).paused, "the release ran a torrent its row had paused");
}

// [ghost-618] r2 D4 alone: a block that arrives for a download the list does not hold, with no ask of ours in that state
// (one asked before its row went, sent at once after: nothing of the engine runs between). It is not written: the part file at its place
// holds no byte of it, also after the row is back and the engine has saved everything
void TstEngineGhost::guardLateBlockNotWritten()
{
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-guard-late"));
    TestPlugin *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(8 * 1024 * 1024 + 41, 717);
    SourceConfig cfg;
    cfg.data = data;
    cfg.bytesPerSec = 2 * 1024 * 1024;   // a block every 8 ms: the next one comes before anything of the engine runs again
    cfg.chunk = 16 * 1024;
    const SearchSource src = ed->addSource(QStringLiteral("ed2k://late"), cfg, QStringLiteral("late"));
    env.engineUp();
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.name = QStringLiteral("Late Sample.bin");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {src};
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    std::shared_ptr<SourceStats> st;
    // where the next block it sends goes (the requests are served in order), and how much of its request is left
    qint64 at = -1, left = 0;
    const auto next = [&] {
        at = -1;
        qint64 sum = 0;
        for (const auto &q : std::as_const(st->requests)) {
            if (st->served < sum + q.second) {
                at = q.first + (st->served - sum);
                left = sum + q.second - st->served;
                return;
            }
            sum += q.second;
        }
    };
    // in the middle of a request (at its end the engine schedules again, and the quiet download lets its source go first)
    QVERIFY2(QTest::qWaitFor([&] {
        for (const auto &x : ed->stats)
            if (x->uri == QLatin1String("ed2k://late")) st = x;
        if (!st || st->served < 256 * 1024) return false;
        next();
        return at >= 0 && left >= 48 * 1024;
    }, 30000), qPrintable(QStringLiteral("served %1, requests %2, first %3+%4").arg(st ? st->served : -1).arg(st ? st->requests.size() : -1)
                              .arg(st && !st->requests.isEmpty() ? st->requests.first().first : -1).arg(st && !st->requests.isEmpty() ? st->requests.first().second : -1)));
    env.engine->testDropRowUnderneath(id);   // no event runs between the look and this: no block came meanwhile
    // the block it sends next, at once (nothing of the engine runs before it: no schedule, no quiet first)
    QPointer<TestSource> src0;
    for (const auto &x : std::as_const(ed->sources))
        if (x) src0 = x;
    QVERIFY(src0);
    emit src0->data(at, data.mid(int(at), 16 * 1024));
    const bool said = guardLines(QStringLiteral("the data dropped")) > 0;
    QTest::qWait(1500);
    env.engine->testPutRowBack(id);
    env.engine->pause(id);   // at once: nothing is asked again before the look below
    env.engineDown(true);
    QFile f(env.root + QStringLiteral("/incomplete/") + id + QStringLiteral(".part"));
    QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(f.fileName()));
    QVERIFY(f.seek(0));
    QCOMPARE(f.read(16 * 1024), data.left(16 * 1024));   // what came before the row went is there (the file is the file)
    QVERIFY(f.seek(at));
    const QByteArray there = f.read(16 * 1024);
    qInfo("the late block at %lld: %lld bytes there, %s", at, qint64(there.size()), there == data.mid(int(at), there.size()) ? "ITS BYTES" : "not its bytes");
    QVERIFY2(there.isEmpty() || there != data.mid(int(at), there.size()), "the block that came after the row went was written");
    QVERIFY2(said, "no line of the block's door (D4)");
}

// [ghost-618] r2 a hold at once after the add (before libtorrent's first status of it, as far as the clock goes): what
// the release gives back is read from libtorrent at the hold, not from a status: auto-managed comes back. A torrent the
// guard holds that is run again (resumeTorrent: runAgain) does not get libtorrent's queue back while held
void TstEngineGhost::guardHoldAtOnceGivesBack()
{
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-guard-atonce"));
    const QString folder = env.root + QStringLiteral("/seed/Film");
    writeFile(folder + QStringLiteral("/film.bin"), randomBytes(512 * 1024 + 9, 619));
    const QByteArray torrent = makeTorrent(folder);
    BtNode b(env.root + QStringLiteral("/nodeB"), false, nullptr, QString(), true);
    QVERIFY(b.start());
    const auto *impl = static_cast<mx::bt::BtPlugin *>(b.plugin.get());
    b.be->torrentsWithRows({});
    QString err;
    const QString id = b.be->addTorrent(QString(), torrent, env.root + QStringLiteral("/incoming"), false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    b.be->torrentsWithRows({QString(40, QLatin1Char('6'))});   // right after its add: it does not name it
    const auto has = [&](lt::torrent_flags_t f) { return (impl->flagsForTests(id) & static_cast<std::uint64_t>(f)) != 0; };
    QVERIFY2(QTest::qWaitFor([&] { return guardLines(id.left(8)) > 0; }, 10000), "not judged");
    QVERIFY(QTest::qWaitFor([&] { return has(lt::torrent_flags::paused) && !has(lt::torrent_flags::auto_managed); }, 5000));
    b.be->resumeTorrent(id);   // run again (as checkSharing or a seed limit does): not under the queue while held
    QTest::qWait(1500);
    QVERIFY2(!has(lt::torrent_flags::auto_managed), "a held torrent got libtorrent's queue back (it would leave upload mode by itself)");
    QVERIFY(has(lt::torrent_flags::upload_mode));
    b.be->torrentsWithRows({id});
    QVERIFY2(QTest::qWaitFor([&] { return has(lt::torrent_flags::auto_managed) && !has(lt::torrent_flags::upload_mode); }, 5000),
             qPrintable(QStringLiteral("flags %1").arg(impl->flagsForTests(id), 0, 16)));
}

// [ghost-618] r2 5000 rows added one by one (a batch of links): the engine tells each new row's torrent only (rowsAdded),
// and makes the whole set at most once a tick, never per add. Measured: the time of the adds and what was told
void TstEngineGhost::guardManyRows()
{
    Env env(QStringLiteral("ghost-guard-many"));
    FakeTorrentBackend tb;
    env.engineUp(&tb, nullptr);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QPair<qint64, qint64> before = env.engine->testRowsTellCounts();
    QLoggingCategory::setFilterRules(QStringLiteral("mx.engine.info=false"));   // 5000 lines of new downloads
    const auto rules = qScopeGuard([] { QLoggingCategory::setFilterRules(QString()); });
    QElapsedTimer t;
    t.start();
    const int n = 5000;
    for (int i = 0; i < n; ++i) {
        DownloadRequest r;
        r.uri = QStringLiteral("magnet:?xt=urn:btih:%1&dn=Sample%2").arg(i + 1, 40, 16, QLatin1Char('0')).arg(i);
        QVERIFY(!env.engine->download(r).isEmpty());
    }
    const qint64 ms = t.elapsed();
    QTest::qWait(2500);   // two ticks
    const QPair<qint64, qint64> after = env.engine->testRowsTellCounts();
    qInfo("%d rows added in %lld ms; the whole set made %lld times, %lld ids told in all", n, ms, after.first - before.first,
          after.second - before.second);
    QVERIFY2(after.first - before.first <= 5, "the whole set is made per add");
    QVERIFY2(after.second - before.second <= qint64(n) * 6 * 3, "every add tells every row");
}

void TstEngineGhost::guardStartWindow_data()
{
    QTest::addColumn<bool>("guard");
    QTest::newRow("without the guard (6.17)") << false;
    QTest::newRow("with the guard") << true;
}

// a torrent's record of an earlier run, half fetched, that no row will name (a row removed while OctoMX stopped: it
// "leaves" at the engine's start): between the plugin's start and the engine's (the program reads the library first)
// 6.17 fetched it. With the core's word that rows are told: it fetches nothing. r2: with no tell at all it stays upload
// only and is not paused (nothing judged); a tell without it holds it, a tell that names it gives back what it was
void TstEngineGhost::guardStartWindow()
{
    QFETCH(bool, guard);
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-guard-start-%1").arg(int(guard)));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = bigSwarm(env, a, 8 * 1024 * 1024 + 3);
    QVERIFY(!s.id.isEmpty());
    const QString profile = env.root + QStringLiteral("/nodeB");
    {
        BtNode b(profile, true);
        QVERIFY(b.start());
        b.ctl->setRateLimits(1024 * 1024, 0);
        QString err;
        QCOMPARE(b.be->addTorrent(QString(), s.torrent, env.root + QStringLiteral("/incoming"), false, {}, &err), s.id);
        int tick = 0;
        QVERIFY(QTest::qWaitFor([&] {
            if (tick++ % 100 == 0) b.ctl->addPeer(s.id, a.endpoint());
            return b.be->snapshot(s.id).totalDone > 1024 * 1024;
        }, 60000));
        b.be->pauseTorrent(s.id);
        QTest::qWait(500);
        b.plugin->stop();
    }
    // the seed's count of what it sent comes a status round late (a loaded machine: seconds): settled first
    for (qint64 last = -1; sentBy(a, s) != last;) {
        last = sentBy(a, s);
        QTest::qWait(2000);
    }
    BtNode b(profile, false, nullptr, QString(), guard);
    QVERIFY(b.start());
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(s.id).hasMetadata; }, 10000));
    b.be->resumeTorrent(s.id);
    QString why;
    const bool nothing = fetchesNothing(a, b, s, 6000, &why);
    if (!guard) {
        QVERIFY2(!nothing, "6.17 fetched in that window: the row does not show it now");
        qInfo("without the guard: %s", qPrintable(why));
        return;
    }
    QVERIFY2(nothing, qPrintable(why));
    // r2 no tell at all for 36 s: nothing is judged, nothing paused, no flag changed: upload only, nothing fetched
    const auto *impl = static_cast<mx::bt::BtPlugin *>(b.plugin.get());
    const auto has = [&](lt::torrent_flags_t f) { return (impl->flagsForTests(s.id) & static_cast<std::uint64_t>(f)) != 0; };
    QVERIFY2(fetchesNothing(a, b, s, 30000, &why), qPrintable(why));
    QCOMPARE(guardLines(s.id.left(8)), 0);
    QVERIFY(has(lt::torrent_flags::upload_mode));
    QVERIFY(!has(lt::torrent_flags::paused));
    QVERIFY(has(lt::torrent_flags::auto_managed));
    // a tell that does not name it judges it: held (paused, not auto-managed) and said
    b.be->torrentsWithRows({});
    QVERIFY2(QTest::qWaitFor([&] { return guardLines(s.id.left(8)) > 0; }, 10000), "a tell without it: no line");
    const QString line = dataguard::linesThisRun().value(0);
    qInfo("%s", qPrintable(line));
    QVERIFY(line.contains(QStringLiteral("torrent without a row (record of an earlier run)")));
    QVERIFY(line.contains(QStringLiteral("came: restored at start from its record; before the block")));
    QVERIFY(QTest::qWaitFor([&] { return has(lt::torrent_flags::paused) && !has(lt::torrent_flags::auto_managed); }, 5000));
    QVERIFY2(fetchesNothing(a, b, s, 3000, &why), qPrintable(why));
    // a tell that names it: as it was before (running, auto-managed, not upload only), and it fetches again
    b.be->torrentsWithRows({s.id});
    QVERIFY(QTest::qWaitFor([&] { return !has(lt::torrent_flags::paused) && has(lt::torrent_flags::auto_managed) && !has(lt::torrent_flags::upload_mode); }, 5000));
    QVERIFY2(!fetchesNothing(a, b, s, 20000, &why), "named again: it does not fetch");
}

void TstEngineGhost::guardDoesNotSlow_data()
{
    QTest::addColumn<bool>("guard");
    QTest::newRow("without the guard") << false;
    QTest::newRow("with the guard") << true;
}

// a row's torrent at loopback speed: as fast with the guard as without (its cost: a set lookup a status, no hold)
void TstEngineGhost::guardDoesNotSlow()
{
    QFETCH(bool, guard);
    static qint64 withoutMs = 0;
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-guard-speed-%1").arg(int(guard)));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = bigSwarm(env, a, 48 * 1024 * 1024 + 11);
    QVERIFY(!s.id.isEmpty());
    BtNode b(env.root + QStringLiteral("/nodeB"), false, nullptr, QString(), guard);
    QVERIFY(b.start());
    upAsTheProgram(env, b);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = s.torrentFile;
    QElapsedTimer clock;
    clock.start();
    const QString id = env.engine->download(r);
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0 && b.be->torrents().contains(s.id)) b.ctl->addPeer(s.id, a.endpoint());
        return env.info(id).state == TransferState::Completed;
    }, 180000));
    const qint64 ms = clock.elapsed();
    qInfo("48 MiB in %lld ms %s the guard", ms, guard ? "with" : "without");
    QCOMPARE(guardLines(QStringLiteral("blocked")), 0);
    if (!guard)
        withoutMs = ms;
    else if (withoutMs > 0)
        QVERIFY2(ms <= withoutMs * 3 / 2 + 3000, qPrintable(QStringLiteral("%1 ms with the guard, %2 ms without").arg(ms).arg(withoutMs)));
}

// [ghostrev2-618] (taken in [ghost-618] r4) the guard's hold is libtorrent's pause + no auto-managed, the same flags as a
// pause of the user. Before, the resume data (saveResume: only the unsure hold and a rename's pause were saved "as they
// were") and the snapshot took it as the user's: after a restart the torrent was restored paused by hand, and the engine's
// reconcile gave a torrent without a row its row back (rowBack) Paused. Here: judged, the plugin stopped (resume data
// saved), started again without the guard: it is not paused by hand
void TstEngineGhost::guardPauseNotSavedAsUsers()
{
    dataguard::resetForTest();
    Env env(QStringLiteral("ghostrev2-pause-saved"));
    const QString folder = env.root + QStringLiteral("/seed/Film");
    writeFile(folder + QStringLiteral("/film.bin"), randomBytes(512 * 1024 + 9, 619));
    const QByteArray torrent = makeTorrent(folder);
    const QString profile = env.root + QStringLiteral("/nodeB");
    const auto pausedFlag = [](const BtNode &n, const QString &id) {
        return (static_cast<mx::bt::BtPlugin *>(n.plugin.get())->flagsForTests(id) & static_cast<std::uint64_t>(lt::torrent_flags::paused)) != 0;
    };
    QString id;
    {
        BtNode b(profile, false, nullptr, QString(), true);
        QVERIFY(b.start());
        b.be->torrentsWithRows({});
        QString err;
        id = b.be->addTorrent(QString(), torrent, env.root + QStringLiteral("/incoming"), false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(id).hasMetadata; }, 10000));
        QTest::qWait(1500);
        QVERIFY(!b.be->snapshot(id).paused);   // it runs (upload only)
        b.be->torrentsWithRows({QString(40, QLatin1Char('5'))});   // a tell that does not name it
        QVERIFY2(QTest::qWaitFor([&] { return guardLines(id.left(8)) > 0; }, 10000), "not judged");
        QVERIFY2(QTest::qWaitFor([&] { return pausedFlag(b, id); }, 5000), "the guard did not pause it");
        QVERIFY2(!b.be->snapshot(id).paused, "shown paused by hand while the guard holds it");
        b.plugin->stop();
    }
    BtNode b(profile);
    QVERIFY(b.start());
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(id).hasMetadata; }, 10000));
    QTest::qWait(1500);
    QVERIFY2(!b.be->snapshot(id).paused, "restored paused by hand: rowBack makes its row Paused");
    QVERIFY2(!pausedFlag(b, id), "restored paused in libtorrent");
}

// [ghost-618] r6 a download removed while it fetches, its removal taken by the worker late (a loaded computer, a note of
// its files written first: BtPlugin::setRemoveDelayForTests). The row is gone at the click, the guard on: before, the
// torrent fetched on until the removal came and the guard judged it a torrent no row names ("blocked", in the Problem
// Report as data without a transfer). Now the click tells the worker at once: nothing more is fetched (upload only),
// no "blocked" line, the removal comes as before and the torrent leaves
void TstEngineGhost::guardRemovalLate()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs MX_TEST_HOOKS (BtPlugin::setRemoveDelayForTests)");
#else
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-guard-removal-late"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a);
    QVERIFY(!s.id.isEmpty());
    BtNode b(env.root + QStringLiteral("/nodeB"), true, nullptr, streamsOf(env), true);   // (the limit holds on the loopback)
    QVERIFY(b.start());
    upAsTheProgram(env, b);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    b.ctl->setRateLimits(256 * 1024, 0);
    DownloadRequest r;
    r.uri = s.torrentFile;
    const QString id = env.engine->download(r);
    int tick = 0;
    QVERIFY2(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0 && b.be->torrents().contains(s.id)) b.ctl->addPeer(s.id, a.endpoint());
        return b.be->snapshot(s.id).totalDone > 512 * 1024;
    }, 60000), "it does not fetch");
    auto *impl = static_cast<mx::bt::BtPlugin *>(b.plugin.get());
    impl->setRemoveDelayForTests(5000);
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(env.engine->downloads().isEmpty());
    QTest::qWait(2000);   // the blocks under way at the click, and A's count of what it sent (a status a second)
    const qint64 sent = sentBy(a, s);
    QTest::qWait(2500);   // the removal not taken yet: before, it fetched on at 256 KiB/s meanwhile (and the guard judged it)
    const qint64 more = sentBy(a, s) - sent;
    QVERIFY2(QTest::qWaitFor([&] { return !b.be->torrents().contains(s.id); }, 15000), "the removal did not come");
    QTest::qWait(1500);
    QVERIFY2(more <= 64 * 1024, qPrintable(QStringLiteral("%1 bytes fetched after the click").arg(more)));
    QVERIFY2(guardLines(s.id.left(8)) == 0, qPrintable(dataguard::linesThisRun().join(QLatin1Char('\n'))));
#endif
}

void TstEngineGhost::guardDamagedRecord_data()
{
    QTest::addColumn<int>("how");
    QTest::newRow("a tell names it before its row's resume") << 0;
    QTest::newRow("its resume while no tell names it") << 1;
}

// [ghost-618] r5 libtorrent's upload_mode of one torrent has two owners: the guard's hold, and a damaged record's
// (btaway-618 item 5, now the r6b hold: Torrent::uploadHold with holdUntilRow, lifted by its row's resume through letFetch). Neither lifts what the other holds:
// 0: the tell that names it ends the guard's hold, and it still fetches nothing until its row's resume; 1: its resume
// comes while the guard holds it (no tell names it): it still fetches nothing, it seeds what it has; the tell that names
// it then lets it fetch. (Before: the guard's release, or the resume, unset upload_mode for both)
void TstEngineGhost::guardDamagedRecord()
{
    QFETCH(int, how);
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-guard-damaged-%1").arg(how));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a);
    QVERIFY(!s.id.isEmpty());
    const QString profile = env.root + QStringLiteral("/nodeB");
    const QString incoming = env.root + QStringLiteral("/incoming");
    {
        BtNode b(profile, false, nullptr, QString(), true);
        QVERIFY(b.start());
        b.be->torrentsWithRows({s.id});
        QString err;
        QCOMPARE(b.be->addTorrent(QString(), s.torrent, incoming, false, {}, &err), s.id);
        int tick = 0;
        QVERIFY2(QTest::qWaitFor([&] {
            if (tick++ % 100 == 0) b.ctl->addPeer(s.id, a.endpoint());
            return b.be->snapshot(s.id).finished;
        }, 60000), "not downloaded");
        QTest::qWait(1500);   // its resume data written
    }
    const QString film = incoming + QStringLiteral("/Film/film.bin");
    QCOMPARE(bytesOf(film), s.film);
    QVERIFY(damageRecordAndFilm(profile, s.id, film));
    BtNode b(profile, false, nullptr, QString(), true);
    QVERIFY(b.start());
    QVERIFY2(restoredAndChecked(b, s, 40000), "not restored and checked in full");
    QString why;
    if (how == 0) {
        b.be->torrentsWithRows({s.id});
        QTest::qWait(1500);
        QVERIFY2(fetchesNothing(a, b, s, 6000, &why), qPrintable(QStringLiteral("before its row's resume: ") + why));
        b.be->resumeTorrent(s.id);
    } else {
        b.be->torrentsWithRows({QString(40, QLatin1Char('7'))});
        QTest::qWait(2500);   // judged (the tell settled)
        b.be->resumeTorrent(s.id);
        QVERIFY2(fetchesNothing(a, b, s, 6000, &why), qPrintable(QStringLiteral("while the guard holds it: ") + why));
        QVERIFY2(seedsWhatItHas(env, b, s, &why), qPrintable(why));
        b.be->torrentsWithRows({s.id});
    }
    int tick = 0;
    QVERIFY2(QTest::qWaitFor([&] {
        if (tick++ % 50 == 0) b.ctl->addPeer(s.id, a.endpoint());
        return b.be->snapshot(s.id).finished;
    }, 60000), "its row's resume (and a tell that names it) did not fetch what it lacks");
    QCOMPARE(bytesOf(film), s.film);
}

void TstEngineGhost::damagedRecordRowless_data()
{
    QTest::addColumn<bool>("withRow");
    QTest::newRow("a seed without its row") << false;
    QTest::newRow("its twin with its row") << true;
}

// [ghost-618] r5 a finished folder torrent, its record damaged while the program was closed (zeroed) and a piece of its
// film zeroed on the disk. Restored from its resume data with a new record and checked in full (btaway-618 item 5): the
// piece is found missing. Without its row (its note): nothing is fetched with a seeder there, what is whole is seeded,
// the start's audit counts it. With its row: the engine runs it by its row and it fetches the piece
void TstEngineGhost::damagedRecordRowless()
{
    QFETCH(bool, withRow);
    dataguard::resetForTest();
    Env env(QStringLiteral("ghost-damaged-%1").arg(int(withRow)));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a);
    QVERIFY(!s.id.isEmpty());
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile, withRow, nullptr, streamsOf(env), true);   // (the limit holds on the loopback)
    QVERIFY(b->start());
    upAsTheProgram(env, *b);
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = s.torrentFile;
    if (withRow)
        b->ctl->setRateLimits(256 * 1024, 0);   // its row still downloads when the program stops (an active row)
    const QString id = env.engine->download(r);
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0 && b->be->torrents().contains(s.id)) b->ctl->addPeer(s.id, a.endpoint());
        return withRow ? b->be->snapshot(s.id).totalDone > 1024 * 1024 : env.info(id).state == TransferState::Completed;
    }, 120000));
    const QString film = fileOn(*b, s, QStringLiteral("film.bin")), subs = fileOn(*b, s, QStringLiteral("subs.bin"));
    if (!withRow) {
        QVERIFY(QTest::qWaitFor([&] { return QFileInfo(subs).size() == s.subs.size(); }, 30000));
        QCOMPARE(bytesOf(film), s.film);
        b->plugin->setSharedFiles(sharedList({film, subs}));
        QTest::qWait(1500);   // the list taken
        env.engine->removeDownload(id, FileRemoval::Keep);
        QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(s.id).noRow; }, 10000));
    }
    QTest::qWait(1500);   // its note and resume data on the disk
    env.engineDown(true);
    b.reset();
    QVERIFY(damageRecordAndFilm(profile, s.id, film));
    b = std::make_unique<BtNode>(profile, false, nullptr, streamsOf(env), true);
    QVERIFY(b->start());
    upAsTheProgram(env, *b);
    if (!withRow)
        b->plugin->setSharedFiles(sharedList({film, subs}));
    QString why;
    if (!withRow) {
        QVERIFY(env.engine->downloads().isEmpty());
        QVERIFY2(restoredAndChecked(*b, s, 40000), "not restored and checked in full");
        const QString audit = env.engine->startAudit();
        QVERIFY2(audit.contains(QLatin1String("seeded without a row 1")) || audit.contains(QLatin1String("(paused or held 1)")), qPrintable(audit));
        QVERIFY2(fetchesNothing(a, *b, s, 8000, &why), qPrintable(why));
        QVERIFY2(seedsWhatItHas(env, *b, s, &why), qPrintable(why));
        QVERIFY2(fetchesNothing(a, *b, s, 2000, &why), qPrintable(why));
        QVERIFY(env.engine->downloads().isEmpty());
        QVERIFY(bytesOf(film) != s.film);
    } else {
        QCOMPARE(env.engine->downloads().size(), 1);
        tick = 0;
        QVERIFY2(QTest::qWaitFor([&] {
            if (tick++ % 50 == 0 && b->be->torrents().contains(s.id)) b->ctl->addPeer(s.id, a.endpoint());
            return b->be->snapshot(s.id).finished && bytesOf(film) == s.film;
        }, 90000), qPrintable(QStringLiteral("its row did not fetch the piece: %1").arg(env.info(id).statusText)));
    }
}

QTEST_MAIN(TstEngineGhost)
#include "tst_engine_ghost.moc"
