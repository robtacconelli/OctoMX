// SPDX-License-Identifier: GPL-3.0-or-later
// [seed-611] step 2 with the REAL BitTorrent plugin (libtorrent), offline on 127.0.0.1: "Remove from the list" of a
// finished torrent whose files are shared lets the torrent go on without its row, seeding the torrent it came from.
//  - the owner's case: a torrent of 4 files, 1 ticked, complete and shared: the row goes, the torrent seeds that file
//    (a third node gets it from it), unsharing it stops it, and a restart changes nothing of that
//  - a torrent with a file that is not shared leaves with its row; Shared Files says why (bt.endedWithRow)
//  - a delete ends the torrent and its files; a row of an unfinished torrent: as 6.10 (its torrent leaves)
//  - the automatic clearing of completed rows takes the same path
//  - the same torrent added again while it runs without its row: the new row has it (same folder, another folder,
//    other files, by its magnet link [clear-612]), and a restart gives no second row
//  - rowless.json gone, cut, full of rubbish or of a later version: the rows come back at the next start (a later
//    version's file is kept as it is), and a second start gives no second row
//  - at a start: a row and a note of the same torrent (the row wins), a delete that was not finished (the torrent
//    leaves, no row), a torrent of v2 only without a row (its row comes back as any other)
//  - a torrent without its row is no candidate for the promotion of another download (it stays as it is)
//  - a profile of 6.10 (MX_ROWLESS_610_MAKE: built against 6.10, it makes one; MX_ROWLESS_610: this build checks the
//    first start; build/rowless610.sh runs both): rows removed there stay removed, a fallback and a promotion in
//    progress keep their rows and torrents, no row appears that the user did not have
#include <QtCore/QDirIterator>
#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/torrent_info.hpp>

#include "bt_node.h"
#ifdef MX_TEST_HOOKS
#include "bt_plugin_impl.h"   // [i77c-618] hangWorkerForTests
#endif
#include "core/dao.h"
#include "engine_env.h"
#include "mx/publish_info.h"
#include "torrent_files.h"

using namespace mx;
using namespace mx::etest;

namespace {

constexpr int kPiece = 64 * 1024;
const QString kPack = QStringLiteral("Sample Pack");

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

QString idOf(const QByteArray &torrent)
{
    lt::error_code ec;
    const lt::add_torrent_params atp = lt::load_torrent_buffer(lt::span<char const>(torrent.constData(), torrent.size()), ec, lt::load_torrent_limits{});
    return ec || !atp.ti ? QString() : QString::fromLatin1(QByteArray(atp.ti->info_hashes().v1.data(), 20).toHex());
}

SharedFile sharedOf(const QString &path)
{
    SharedFile s;
    s.path = path;
    s.name = QFileInfo(path).fileName();
    s.size = QFileInfo(path).size();
    s.mtime = QFileInfo(path).lastModified();
    return s;
}

QList<SharedFile> sharedList(const QStringList &paths)
{
    QList<SharedFile> l;
    for (const QString &p : paths)
        l << sharedOf(p);
    return l;
}

// one seed (node A) of a torrent of `n` files in a folder; the .torrent lies in <root>/torrents
struct Swarm {
    QString id, torrentFile;
    QByteArray torrent;
    QStringList names;   // the files' names in the torrent's folder, in the torrent's order
    QList<QByteArray> data;
};

Swarm makeSwarm(Env &env, BtNode &a, int n, qint64 size)
{
    Swarm s;
    const QString folder = env.root + QStringLiteral("/seed/") + kPack;
    for (int i = 0; i < n; ++i) {
        const QString name = QStringLiteral("part %1.bin").arg(i + 1);
        const QByteArray d = randomBytes(size + 7919 * i, 610 + i);
        writeFile(folder + QLatin1Char('/') + name, d);
        s.names << name;
        s.data << d;
    }
    s.torrent = makeTorrent(folder);
    s.torrentFile = env.root + QStringLiteral("/torrents/pack.torrent");
    writeFile(s.torrentFile, s.torrent);
    QString err;
    s.id = a.be->addTorrent(QString(), s.torrent, env.root + QStringLiteral("/seed"), false, {}, &err);
    if (s.id != idOf(s.torrent))
        qWarning("seed node: %s", qPrintable(err));
    if (!QTest::qWaitFor([&] { return a.be->snapshot(s.id).finished; }, 60000))
        qWarning("the seed did not check its torrent");
    return s;
}

// the torrent's file `i` on node n, where its files are now
QString fileOn(BtNode &n, const Swarm &s, int i)
{
    const TorrentSnapshot sn = n.be->snapshot(s.id);
    if (sn.savePath.isEmpty())
        return QString();
    for (const TorrentFile &f : sn.files)
        if (QDir::fromNativeSeparators(f.path).endsWith(QLatin1Char('/') + s.names.at(i)))
            return QDir::cleanPath(QDir(sn.savePath).filePath(QDir::fromNativeSeparators(f.path)));
    return QString();
}

// the torrent's file `i` on node n is complete there (written whole, where the snapshot says)
bool fileComplete(BtNode &n, const Swarm &s, int i)
{
    const QString p = fileOn(n, s, i);
    return !p.isEmpty() && QFileInfo(p).size() == s.data.at(i).size() && bytesOf(p) == s.data.at(i);
}

// a download of the swarm's torrent into the engine of node b, files `wanted` (empty: all), finished
QString download(Env &env, BtNode &a, BtNode &b, const Swarm &s, const QList<int> &wanted, const QString &saveDir = QString(),
                 const QString &uri = QString())
{
    DownloadRequest r;
    r.uri = uri.isEmpty() ? s.torrentFile : uri;
    r.wantedFiles = wanted;
    r.saveDir = saveDir;
    const QString id = env.engine->download(r);
    if (!QTest::qWaitFor([&] { return !b.be->snapshot(s.id).id.isEmpty(); }, 10000))
        qWarning("the torrent did not reach the plugin");
    int tick = 0;
    if (!QTest::qWaitFor([&] {
            if (tick++ % 100 == 0)
                b.ctl->addPeer(s.id, a.endpoint());
            return env.info(id).state == TransferState::Completed;
        }, 120000))
        qWarning("not finished: %s", qPrintable(QString(env.info(id).statusText)));
    return id;
}

bool hasRowOf(Env &env, const QString &name)
{
    for (const TransferInfo &t : env.engine->downloads())
        if (t.name == name)
            return true;
    return false;
}

// node b (plugin and engine) stops cleanly and starts again on the same profile and database
void restart(Env &env, std::unique_ptr<BtNode> &b, const QString &profile)
{
    env.engineDown(true);
    b.reset();
    b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
}

#ifdef MX_BT_ROWLESS
PublishReason reasonOf(BtNode &n, const QString &path) { return n.plugin->publishInfo(sharedOf(path)).reason; }
#endif

// a copy of a folder (the records of a plugin while it is stopped)
bool copyDir(const QString &from, const QString &to)
{
    QDirIterator it(from, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString src = it.next();
        const QString dst = to + src.mid(from.size());
        QDir().mkpath(QFileInfo(dst).absolutePath());
        if (!QFile::copy(src, dst))
            return false;
    }
    return true;
}

bool writeJsonFile(const QString &path, const QJsonObject &o)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(QJsonDocument(o).toJson()) > 0;
}

QStringList rowNames(Env &env)
{
    QStringList l;
    for (const TransferInfo &t : env.engine->downloads())
        l << t.name;
    l.sort();
    return l;
}

} // namespace

class TstEngineRowless : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { qputenv("MX_PORT_MAPPING", "0"); }
    void oneTickedFileGoesOn();            // the owner's case
    void unsharedFileLeavesWithRow();
    void deleteEndsTorrent();
    void unfinishedRowAsBefore();
    void autoClearTakesSamePath();
    void addedAgain_data();
    void addedAgain();
    void notesLost_data();
    void notesLost();
    void rowAndNoteAtStart();
    void deleteWaitingAtStart();
    void v2OnlyTorrent();
    void noPromotionToRowless();
    void userFileInOldFolder_data();
    void userFileInOldFolder();
    void ownFileWrittenOverNeighbourTicked_data();   // [btfix11-618]
    void ownFileWrittenOverNeighbourTicked();
    void writtenOverThenNeighbourSelected_data();
    void writtenOverThenVerified();
    void writtenOverThenNeighbourSelected();
    void pauseWhileItsFilesAreAsked();   // [i77c-618]
    void notBelowStreams();
    void from610();
};

#ifndef MX_BT_ROWLESS
// built against 6.10 (from610 makes its profile): the rest needs 6.11
void TstEngineRowless::oneTickedFileGoesOn() { QSKIP("6.10"); }
void TstEngineRowless::unsharedFileLeavesWithRow() { QSKIP("6.10"); }
void TstEngineRowless::deleteEndsTorrent() { QSKIP("6.10"); }
void TstEngineRowless::unfinishedRowAsBefore() { QSKIP("6.10"); }
void TstEngineRowless::autoClearTakesSamePath() { QSKIP("6.10"); }
void TstEngineRowless::addedAgain_data() {}
void TstEngineRowless::addedAgain() { QSKIP("6.10"); }
void TstEngineRowless::notesLost_data() {}
void TstEngineRowless::notesLost() { QSKIP("6.10"); }
void TstEngineRowless::rowAndNoteAtStart() { QSKIP("6.10"); }
void TstEngineRowless::deleteWaitingAtStart() { QSKIP("6.10"); }
void TstEngineRowless::v2OnlyTorrent() { QSKIP("6.10"); }
void TstEngineRowless::noPromotionToRowless() { QSKIP("6.10"); }
void TstEngineRowless::userFileInOldFolder_data() {}
void TstEngineRowless::userFileInOldFolder() { QSKIP("6.10"); }
void TstEngineRowless::ownFileWrittenOverNeighbourTicked_data() {}
void TstEngineRowless::ownFileWrittenOverNeighbourTicked() { QSKIP("6.10"); }
void TstEngineRowless::writtenOverThenNeighbourSelected_data() {}
void TstEngineRowless::writtenOverThenNeighbourSelected() { QSKIP("6.10"); }
void TstEngineRowless::writtenOverThenVerified() { QSKIP("6.10"); }
void TstEngineRowless::pauseWhileItsFilesAreAsked() { QSKIP("6.10"); }
void TstEngineRowless::notBelowStreams() { QSKIP("6.10"); }
#else

// a torrent of 4 files, only 1 was ticked and is complete and shared: its row goes, the torrent goes on seeding that
// one file with the original torrent; unsharing it stops everything; after a restart the same
void TstEngineRowless::oneTickedFileGoesOn()
{
    Env env(QStringLiteral("rowless-owner"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 4, 3 * 1024 * 1024);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, *b, s, {1});
    QCOMPARE(env.info(id).state, TransferState::Completed);
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(*b, s, 1); }, 30000));
    const QString file = fileOn(*b, s, 1);
    QVERIFY(!QFileInfo::exists(fileOn(*b, s, 0)) || QFileInfo(fileOn(*b, s, 0)).size() < s.data.at(0).size());
    shareNow(*b->plugin, sharedList({file}));

    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY(b->be->torrents().contains(s.id));
    QVERIFY(b->be->snapshot(s.id).noRow);
    QTest::qWait(1500);   // nothing takes it out later
    QVERIFY(b->be->torrents().contains(s.id));
    QVERIFY(!b->be->snapshot(s.id).paused);
    QCOMPARE(reasonOf(*b, file), PublishReason::BtKeptTorrent);
    QVERIFY(QFileInfo::exists(file));

    // after a restart the same: no row comes back, it seeds the original torrent; a third node gets the file from it
    restart(env, b, profile);
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY(b->be->torrents().contains(s.id));
    QVERIFY(b->be->snapshot(s.id).noRow);
    shareNow(*b->plugin, sharedList({file}));
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(s.id).paused; }, 20000));
    {
        BtNode c(env.root + QStringLiteral("/nodeC"));
        QVERIFY(c.start());
        QString err;
        QCOMPARE(c.be->addTorrent(QString(), s.torrent, env.root + QStringLiteral("/leech"), false, {1}, &err), s.id);
        int tick = 0;
        QVERIFY2(QTest::qWaitFor([&] {
                     if (tick++ % 100 == 0)
                         c.ctl->addPeer(s.id, b->endpoint());   // only node B: A is not named to it
                     return fileComplete(c, s, 1);
                 }, 120000),
                 "the third node did not get the file from the torrent without its row");
    }

    // unsharing it stops everything; after a restart the same
    shareNow(*b->plugin, {});
    QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(s.id).paused; }, 20000));
    QVERIFY(b->be->snapshot(s.id).noRow);
    restart(env, b, profile);
    QVERIFY(env.engine->downloads().isEmpty());
    shareNow(*b->plugin, {});
    QTest::qWait(1500);
    QVERIFY(b->be->torrents().contains(s.id));
    QVERIFY(b->be->snapshot(s.id).paused);
    QVERIFY(b->be->snapshot(s.id).noRow);
    // shared again: it seeds again
    shareNow(*b->plugin, sharedList({file}));
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(s.id).paused; }, 20000));
    QVERIFY(env.engine->downloads().isEmpty());
}

// a torrent with a file that is not shared leaves with its row (until step 4); Shared Files says why, also after a
// restart; its files stay
void TstEngineRowless::unsharedFileLeavesWithRow()
{
    Env env(QStringLiteral("rowless-unshared"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 2, 2 * 1024 * 1024);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, *b, s, {});
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(*b, s, 0) && fileComplete(*b, s, 1); }, 30000));
    const QString f0 = fileOn(*b, s, 0), f1 = fileOn(*b, s, 1);
    shareNow(*b->plugin, sharedList({f0}));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return !b->be->torrents().contains(s.id); }, 30000));
    QVERIFY(QFileInfo::exists(f0) && QFileInfo::exists(f1));
    const PublishInfo pi = b->plugin->publishInfo(sharedOf(f0));
    QCOMPARE(pi.reason, PublishReason::BtEndedWithRow);
    QCOMPARE(pi.state, PublishState::NotPossible);
    QCOMPARE(pi.args.value(0).toString(), s.names.at(1));
    QCOMPARE(pi.args.value(1).toBool(), false);
    // temporary files of the plugin's own files that a stop cut (written before this start): they go at the start; one
    // of this run and a file of another kind stay
    const QString dataDir = profile + QStringLiteral("/bt/");
    const QStringList cutOnes{dataDir + QStringLiteral("ended-with-row.json.Ab12Cd"), dataDir + QStringLiteral("private-files.json.Zx98Yw")};
    const QStringList staying{dataDir + QStringLiteral("ended-with-row.json.Qq11Ww"), dataDir + QStringLiteral("ended-with-row.json.bak")};
    for (const QString &p : cutOnes + staying)
        writeFile(p, "{\"v\":1,\"fi");
    for (const QString &p : cutOnes + QStringList{staying.at(1)}) {
        QFile f(p);
        QVERIFY(f.open(QIODevice::ReadWrite) && f.setFileTime(QDateTime::currentDateTime().addDays(-1), QFileDevice::FileModificationTime));
    }
    restart(env, b, profile);
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY(!b->be->torrents().contains(s.id));
    shareNow(*b->plugin, sharedList({f0}));
    QCOMPARE(reasonOf(*b, f0), PublishReason::BtEndedWithRow);
    for (const QString &p : cutOnes)
        QVERIFY2(QTest::qWaitFor([&] { return !QFileInfo::exists(p); }, 10000), qPrintable(p));
    for (const QString &p : staying)
        QVERIFY2(QFileInfo::exists(p), qPrintable(p));
    // the explanations damaged: dropped, nothing frozen (a later version's file would be kept)
    {
        const QString ended = dataDir + QStringLiteral("ended-with-row.json");
        const QByteArray good = bytesOf(ended);
        QVERIFY(good.contains(s.names.at(1).toUtf8()));
        env.engineDown(true);
        b.reset();
        writeFile(ended, good.left(20));
        b = std::make_unique<BtNode>(profile);
        QVERIFY(b->start());
        env.engineUp(b->be, b->plugin.get());
        shareNow(*b->plugin, sharedList({f0}));
        QVERIFY(reasonOf(*b, f0) != PublishReason::BtEndedWithRow);
        // back as it was for the rest of this function
        env.engineDown(true);
        b.reset();
        writeFile(ended, good);
        b = std::make_unique<BtNode>(profile);
        QVERIFY(b->start());
        env.engineUp(b->be, b->plugin.get());
        shareNow(*b->plugin, sharedList({f0}));
        QCOMPARE(reasonOf(*b, f0), PublishReason::BtEndedWithRow);
    }
    // the file changed: the explanation goes
    {
        QFile f(f0);
        QVERIFY(f.open(QIODevice::Append));
        f.write("x");
    }
    shareNow(*b->plugin, sharedList({f0}));
    // [i77-618] the notes are looked at on the plugin's path thread after the list: a moment later
    QTRY_VERIFY_WITH_TIMEOUT(reasonOf(*b, f0) != PublishReason::BtEndedWithRow, 5000);
}

// "Delete the files": the torrent ends at once, its files go
void TstEngineRowless::deleteEndsTorrent()
{
    Env env(QStringLiteral("rowless-delete"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 2, 1024 * 1024);
    BtNode b(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b.start());
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, b, s, {});
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(b, s, 0) && fileComplete(b, s, 1); }, 30000));
    const QString f0 = fileOn(b, s, 0), f1 = fileOn(b, s, 1);
    shareNow(*b.plugin, sharedList({f0, f1}));
    env.engine->removeDownload(id, FileRemoval::Delete);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->torrents().contains(s.id); }, 30000));
    QVERIFY(QTest::qWaitFor([&] { return !QFileInfo::exists(f0) && !QFileInfo::exists(f1); }, 30000));
}

// a row of an unfinished torrent removed with its files kept: its torrent leaves as in 6.10 (D3)
void TstEngineRowless::unfinishedRowAsBefore()
{
    Env env(QStringLiteral("rowless-unfinished"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 2, 8 * 1024 * 1024);
    BtNode b(env.root + QStringLiteral("/nodeB"), /*limitLan*/ true);
    QVERIFY(b.start());
    b.ctl->setRateLimits(256 * 1024, 0);
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = s.torrentFile;
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(s.id).id.isEmpty(); }, 10000));
    b.ctl->addPeer(s.id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(s.id).totalDone > 512 * 1024; }, 60000));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->torrents().contains(s.id); }, 30000));
    QVERIFY(env.engine->downloads().isEmpty());
}

// the setting that clears completed rows by itself takes the same path
void TstEngineRowless::autoClearTakesSamePath()
{
    Env env(QStringLiteral("rowless-autoclear"));
    env.settings.setValue(QString(keys::transfers::AutoClearCompleted), true);
    env.settings.setValue(QString(keys::transfers::ClearCompleteDownloadsSec), 4);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 3, 1024 * 1024);
    BtNode b(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b.start());
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QString id;
    {
        DownloadRequest r;
        r.uri = s.torrentFile;
        r.wantedFiles = {2};
        id = env.engine->download(r);
    }
    QVERIFY(QTest::qWaitFor([&] { return !b.be->snapshot(s.id).id.isEmpty(); }, 10000));
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0)
            b.ctl->addPeer(s.id, a.endpoint());
        return env.info(id).state == TransferState::Completed && fileComplete(b, s, 2);
    }, 120000));
    shareNow(*b.plugin, sharedList({fileOn(b, s, 2)}));   // as the library does it after the completion
    QVERIFY(QTest::qWaitFor([&] { return env.engine->downloads().isEmpty(); }, 20000));
    QVERIFY(b.be->torrents().contains(s.id));
    QVERIFY(b.be->snapshot(s.id).noRow);
    QTest::qWait(1000);
    QVERIFY(b.be->torrents().contains(s.id));
}

void TstEngineRowless::addedAgain_data()
{
    QTest::addColumn<QString>("kind");
    QTest::newRow("same folder") << QStringLiteral("same");
    QTest::newRow("another folder") << QStringLiteral("folder");
    QTest::newRow("other files") << QStringLiteral("files");
    QTest::newRow("while held") << QStringLiteral("held");   // its file unshared and a restart: held out of the session
    QTest::newRow("by magnet") << QStringLiteral("magnet");   // [clear-612] added again by its magnet link, not its .torrent file
}

// the same torrent added again while it goes on without its row: the new row has it (the note goes before the row
// reaches it); a restart gives no second row
void TstEngineRowless::addedAgain()
{
    QFETCH(QString, kind);
    Env env(QStringLiteral("rowless-again-") + kind);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 3, 1024 * 1024);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, *b, s, {1});
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(*b, s, 1); }, 30000));
    const QString file = fileOn(*b, s, 1);
    shareNow(*b->plugin, sharedList({file}));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(b->be->snapshot(s.id).noRow);
    if (kind == QLatin1String("held")) {
        shareNow(*b->plugin, {});
        QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(s.id).paused; }, 20000));
        restart(env, b, profile);
        shareNow(*b->plugin, {});
        QTest::qWait(1000);
        QVERIFY(b->be->snapshot(s.id).noRow);
    }

    // other files: the row asks for file 0 only; the file the torrent seeds stays wanted beside it (one row has both)
    const QList<int> wanted = kind == QLatin1String("files") ? QList<int>{0} : QList<int>{1};
    const QString elsewhere = env.root + QStringLiteral("/elsewhere");
    const QString saveDir = kind == QLatin1String("folder") ? elsewhere : QString();
    const QString magnet = kind == QLatin1String("magnet") ? QStringLiteral("magnet:?xt=urn:btih:%1&dn=%2").arg(s.id, kPack) : QString();
    const QString again = download(env, a, *b, s, wanted, saveDir, magnet);
    QCOMPARE(env.info(again).state, TransferState::Completed);
    QVERIFY(!b->be->snapshot(s.id).noRow);
    QCOMPARE(env.engine->downloads().size(), 1);
    if (kind == QLatin1String("files")) {
        QVERIFY(QTest::qWaitFor([&] { return fileComplete(*b, s, 0); }, 30000));
        QVERIFY(b->be->snapshot(s.id).files.value(1).priority > 0);
        QVERIFY(b->be->snapshot(s.id).files.value(2).priority <= 0);
    }
    QVERIFY(fileComplete(*b, s, 1));
    QCOMPARE(fileOn(*b, s, 1), file);   // where it was: the row has the torrent in its folder
    QVERIFY(QDir(elsewhere + QLatin1Char('/') + kPack).isEmpty());
    restart(env, b, profile);
    QCOMPARE(env.engine->downloads().size(), 1);
    QVERIFY(b->be->torrents().contains(s.id));
    QVERIFY(!b->be->snapshot(s.id).noRow);
    QVERIFY(QTest::qWaitFor([&] { return env.engine->downloads().value(0).state == TransferState::Completed; }, 30000));
}

void TstEngineRowless::notesLost_data()
{
    QTest::addColumn<QString>("kind");
    QTest::newRow("gone") << QStringLiteral("gone");
    QTest::newRow("cut") << QStringLiteral("cut");
    QTest::newRow("rubbish") << QStringLiteral("rubbish");
    QTest::newRow("later version") << QStringLiteral("newer");
}

// the notes of the torrents without a row are gone, cut, rubbish or of a later version at the start: every such torrent
// gets its row back (nothing runs that nobody sees); a later version's file stays as it is; a second start gives no
// second row
void TstEngineRowless::notesLost()
{
    QFETCH(QString, kind);
    Env env(QStringLiteral("rowless-notes-") + kind);
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 2, 1024 * 1024);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, *b, s, {0});
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(*b, s, 0); }, 30000));
    const QString file = fileOn(*b, s, 0);
    shareNow(*b->plugin, sharedList({file}));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(b->be->snapshot(s.id).noRow);
    env.engineDown(true);
    b.reset();

    const QString notes = profile + QStringLiteral("/bt/torrents/rowless.json");
    const QByteArray was = bytesOf(notes);
    QVERIFY2(was.contains(s.id.toLatin1()), was.constData());
    QByteArray now;
    if (kind == QLatin1String("gone")) {
        QVERIFY(QFile::remove(notes));
    } else if (kind == QLatin1String("cut")) {
        now = was.left(was.size() / 2);
    } else if (kind == QLatin1String("rubbish")) {
        now = QByteArray("\x01\x02 not the notes at all \xff", 24);
    } else {
        now = was;
        now.replace(",\"v\":1}", ",\"v\":2}");
        QVERIFY(now != was);
    }
    if (!now.isEmpty())
        writeFile(notes, now);

    b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    QCOMPARE(env.engine->downloads().size(), 1);
    QVERIFY(hasRowOf(env, kPack));
    QVERIFY(!b->be->snapshot(s.id).noRow);
    QVERIFY(QTest::qWaitFor([&] { return env.engine->downloads().value(0).state == TransferState::Completed; }, 30000));
    // its row is a row: removing it with its files kept lets the torrent go on again, unless the notes are of a later
    // version (nothing is written into them)
    if (kind == QLatin1String("newer")) {
        QCOMPARE(bytesOf(notes), now);
        restart(env, b, profile);
        QCOMPARE(env.engine->downloads().size(), 1);
        QCOMPARE(bytesOf(notes), now);
        return;
    }
    restart(env, b, profile);
    QCOMPARE(env.engine->downloads().size(), 1);
    QVERIFY(QTest::qWaitFor([&] { return env.engine->downloads().value(0).state == TransferState::Completed; }, 30000));
    shareNow(*b->plugin, sharedList({file}));
    env.engine->removeDownload(env.engine->downloads().value(0).id, FileRemoval::Keep);
    QVERIFY(b->be->snapshot(s.id).noRow);
}

// a row and a note of the same torrent at a start (the row came back into the database, the note stayed): the row
// wins, the note goes, the torrent runs with its row; a second start the same
void TstEngineRowless::rowAndNoteAtStart()
{
    Env env(QStringLiteral("rowless-both"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 2, 1024 * 1024);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, *b, s, {0});
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(*b, s, 0); }, 30000));
    const QString file = fileOn(*b, s, 0);
    env.engineDown(true);
    DownloadsDao dao(env.db.get());
    DownloadRecord rec;
    QVERIFY(dao.get(id, &rec));
    env.engineUp(b->be, b->plugin.get());
    shareNow(*b->plugin, sharedList({file}));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(b->be->snapshot(s.id).noRow);
    env.engineDown(true);
    b.reset();
    const QString notes = profile + QStringLiteral("/bt/torrents/rowless.json");
    QVERIFY(bytesOf(notes).contains(s.id.toLatin1()));
    QVERIFY(dao.upsert(rec));   // the row is back in the database, the note is there too

    b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    QVERIFY(b->be->snapshot(s.id).noRow);
    env.engineUp(b->be, b->plugin.get());
    QCOMPARE(env.engine->downloads().size(), 1);
    QCOMPARE(env.engine->downloads().value(0).id, id);
    QVERIFY(!b->be->snapshot(s.id).noRow);
    QVERIFY2(QTest::qWaitFor([&] { return !bytesOf(notes).contains(s.id.toLatin1()); }, 10000), "the note stays beside the row");
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).state == TransferState::Completed; }, 30000));
    // held at the start without its row (no shared list yet): taken back at once, and with the list it seeds as the
    // finished row's torrent it is
    shareNow(*b->plugin, sharedList({file}));
    QVERIFY2(QTest::qWaitFor([&] { return !b->be->snapshot(s.id).paused; }, 20000), "the row's torrent stays held");
    restart(env, b, profile);
    QCOMPARE(env.engine->downloads().size(), 1);
    QVERIFY(!b->be->snapshot(s.id).noRow);
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).state == TransferState::Completed; }, 30000));
}

// a delete that was not finished when OctoMX stopped (its torrent still in the plugin's records, the delete noted): at
// the start the torrent leaves, no row comes back, also at the start after
void TstEngineRowless::deleteWaitingAtStart()
{
    Env env(QStringLiteral("rowless-delete-start"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 2, 1024 * 1024);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, *b, s, {});
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(*b, s, 0) && fileComplete(*b, s, 1); }, 30000));
    const QString f0 = fileOn(*b, s, 0), f1 = fileOn(*b, s, 1);
    env.engineDown(true);
    b.reset();
    const QString records = profile + QStringLiteral("/bt/torrents");
    const QString saved = env.root + QStringLiteral("/records-before");
    QVERIFY(copyDir(records, saved));
    b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    shareNow(*b->plugin, sharedList({f0, f1}));
    env.engine->removeDownload(id, FileRemoval::Delete);
    const QString journal = env.root + QStringLiteral("/pending-deletes.json");
    // [i77-618] written on the list writer's thread before the delete runs (not on the window's): a moment later (no
    // signal tells it; [i77c-618] the row stays in the database until it is written)
    QTRY_VERIFY_WITH_TIMEOUT(bytesOf(journal).contains(s.id.toLatin1()), 5000);
    const QByteArray noted = bytesOf(journal);
    QVERIFY2(noted.contains(s.id.toLatin1()), noted.constData());
    QVERIFY(QTest::qWaitFor([&] { return !b->be->torrents().contains(s.id); }, 30000));
    env.engineDown(true);
    b.reset();
    // as a stop before the plugin took the torrent out: its records are there, the delete is noted
    QVERIFY(QDir(records).removeRecursively());
    QVERIFY(copyDir(saved, records));
    writeFile(journal, noted);

    b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    QVERIFY(b->be->torrents().contains(s.id));
    env.engineUp(b->be, b->plugin.get());
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY2(QTest::qWaitFor([&] { return !b->be->torrents().contains(s.id); }, 30000), "the torrent of the delete stays");
    QTest::qWait(1000);
    QVERIFY(env.engine->downloads().isEmpty());
    restart(env, b, profile);
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY(!b->be->torrents().contains(s.id));
}

// a torrent of v2 only in the session without a row and without a note (its notes were lost): its row comes back as
// any other's, finished; removed again with its files shared it goes on without its row, also after a restart
void TstEngineRowless::v2OnlyTorrent()
{
    Env env(QStringLiteral("rowless-v2"));
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    const QString folder = env.root + QStringLiteral("/v2/") + kPack;
    QStringList files;
    for (int i = 0; i < 2; ++i) {
        files << folder + QStringLiteral("/part %1.bin").arg(i + 1);
        writeFile(files.last(), randomBytes(700 * 1024 + 4099 * i, 900 + i));
    }
    lt::create_torrent ct(mxtest::torrentFiles(QDir::toNativeSeparators(folder).toStdString()), kPiece, lt::create_torrent::v2_only);
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(QFileInfo(folder).absolutePath()).toStdString());
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    const QByteArray torrent(out.data(), int(out.size()));
    QString err;
    const QString tid = b->be->addTorrent(QString(), torrent, env.root + QStringLiteral("/v2"), false, {}, &err);
    QVERIFY2(!tid.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return b->be->snapshot(tid).finished; }, 30000));
    qInfo("a torrent of v2 only is known as %s (%d characters)", qPrintable(tid.left(8)), int(tid.size()));

    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QCOMPARE(env.engine->downloads().size(), 1);
    const QString id = env.engine->downloads().value(0).id;
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).state == TransferState::Completed; }, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(b->be->torrents().size(), 1);   // the row has the torrent: no second one
    shareNow(*b->plugin, sharedList(files));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY(b->be->snapshot(tid).noRow);
    restart(env, b, profile);
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY(b->be->snapshot(tid).noRow);
    shareNow(*b->plugin, sharedList(files));
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).paused; }, 20000));
}

// a torrent that goes on without its row is no candidate for the promotion of another download: a download of the
// same file from eD2k that learns the torrent's identity is not promoted to it (as for a torrent another row or the
// library has), finishes from eD2k, and the torrent stays as it was, without a row, seeding
void TstEngineRowless::noPromotionToRowless()
{
    constexpr qint64 P = hash::Ed2kHasher::PartSize;
    Env env(QStringLiteral("rowless-promote"));
    const QByteArray data = randomBytes(2 * P + 333, 56);
    const QString src = env.root + QStringLiteral("/seed/sample.bin");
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

    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *links = env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    QString first;
    {
        DownloadRequest r;
        r.uri = torrentFile;
        first = env.engine->download(r);
    }
    QVERIFY(QTest::qWaitFor([&] { return !b->be->snapshot(tid).id.isEmpty(); }, 10000));
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0)
            b->ctl->addPeer(tid, a.endpoint());
        return env.info(first).state == TransferState::Completed;
    }, 120000));
    const QString file = env.info(first).savePath;
    QCOMPARE(bytesOf(file), data);
    shareNow(*b->plugin, sharedList({file}));
    env.engine->removeDownload(first, FileRemoval::Keep);
    QVERIFY(b->be->snapshot(tid).noRow);
    const QString savePath = b->be->snapshot(tid).savePath;

    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 4 << 20;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://sample"), c, QStringLiteral("30.0.0.1:4662"));
    DownloadRequest r;
    r.name = QStringLiteral("sample.bin");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {s};
    const QString id = env.engine->download(r);
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done > 0; }, 30000));
    FileHashes all = r.hashes;
    all.btih = QByteArray::fromHex(tid.toLatin1());
    links->emitHashLinks(r.hashes, all, data.size());
    QVERIFY2(env.waitDone(id, 120000), qPrintable(env.info(id).statusText));
    QCOMPARE(env.engine->debugInfo(id).value(QStringLiteral("store")).toString(), QStringLiteral("part"));
    QCOMPARE(bytesOf(env.info(id).savePath), data);
    QVERIFY(env.info(id).savePath != file);
    QCOMPARE(env.engine->downloads().size(), 1);
    QVERIFY(b->be->torrents().contains(tid));
    QVERIFY(b->be->snapshot(tid).noRow);
    QVERIFY(!b->be->snapshot(tid).paused);
    QCOMPARE(b->be->snapshot(tid).savePath, savePath);
    restart(env, b, profile);
    QCOMPARE(env.engine->downloads().size(), 1);
    QVERIFY(b->be->snapshot(tid).noRow);
}

void TstEngineRowless::userFileInOldFolder_data()
{
    QTest::addColumn<bool>("deleteAfter");
    QTest::newRow("added again") << false;
    QTest::newRow("added again, then deleted with its files") << true;
}

// rev2-611 F2: the torrent goes on without its row in its folder; the user puts a document of their own there under the
// name of a file of the torrent that was never ticked, then adds the same torrent again into ANOTHER folder and ticks
// that file. The row takes the torrent where it is (and says so), the user's document is never written into: that file
// is not downloaded (and the row says why); a delete of the row with its files leaves the document too
void TstEngineRowless::userFileInOldFolder()
{
    QFETCH(bool, deleteAfter);
    Env env(QStringLiteral("rowless-user") + QString::number(int(deleteAfter)));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 3, 1024 * 1024);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, *b, s, {1});
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(*b, s, 1); }, 30000));
    const QString file = fileOn(*b, s, 1);
    shareNow(*b->plugin, sharedList({file}));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(b->be->snapshot(s.id).noRow);
    const QString old0 = QFileInfo(file).absolutePath() + QLatin1Char('/') + s.names.at(0);
    const QByteArray mine = QByteArray(300 * 1024, 'U') + "the user's own document";
    QFile::remove(old0);
    writeFile(old0, mine);
    QTest::qWait(1500);
    QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
    const QString elsewhere = env.root + QStringLiteral("/elsewhere");
    const QString again = download(env, a, *b, s, {0}, elsewhere);
    QCOMPARE(env.info(again).state, TransferState::Completed);
    QTest::qWait(2000);
    QVERIFY2(QFileInfo::exists(old0) && bytesOf(old0) == mine, "the user's file in the old folder was written into or deleted");
    QVERIFY(fileComplete(*b, s, 1));
    QVERIFY(b->be->snapshot(s.id).files.value(0).priority <= 0);
    QVERIFY(!QFileInfo::exists(elsewhere + QLatin1Char('/') + kPack));
    QStringList said;
    for (const QList<QVariant> &n : std::as_const(notices))
        if (n.value(0).toString() == again)
            said << n.value(1).toString();
    qInfo() << "the row said:" << said;
    QCOMPARE(said.size(), 2);
    QVERIFY2(said.at(0).contains(QStringLiteral("already here and seeding"))
                 && said.at(0).contains(QDir::toNativeSeparators(b->be->snapshot(s.id).savePath)) && said.at(0).contains(QDir::toNativeSeparators(elsewhere)),
             qPrintable(said.at(0)));
    QVERIFY2(said.at(1).startsWith(s.names.at(0)) && said.at(1).contains(QStringLiteral("did not make")), qPrintable(said.at(1)));
    if (deleteAfter) {
        env.engine->removeDownload(again, FileRemoval::Delete);
        QVERIFY(QTest::qWaitFor([&] { return !b->be->torrents().contains(s.id); }, 30000));
        QTest::qWait(3000);
        QVERIFY2(QFileInfo::exists(old0) && bytesOf(old0) == mine, "the user's file went with the delete of the row");
        return;
    }
    restart(env, b, profile);
    QTest::qWait(2000);
    QVERIFY2(QFileInfo::exists(old0) && bytesOf(old0) == mine, "the user's file was written into after a restart");
    QCOMPARE(env.engine->downloads().size(), 1);
}

void TstEngineRowless::ownFileWrittenOverNeighbourTicked_data()
{
    QTest::addColumn<bool>("whole");
    QTest::addColumn<bool>("askForIt");
    QTest::addColumn<QString>("then");   // what comes after the notice
    QTest::addColumn<QString>("how");    // the user's file comes there
    QTest::newRow("the file was whole") << true << true << QString() << QString();
    QTest::newRow("the piece it shares was missing, only its neighbour ticked") << false << false << QString() << QString();
    QTest::newRow("the piece it shares was missing, then Select Files") << false << true << QStringLiteral("select") << QString();
    QTest::newRow("removed and written new, then Select Files") << false << true << QStringLiteral("select") << QStringLiteral("new");
    QTest::newRow("another file renamed over it, then Select Files") << false << true << QStringLiteral("select") << QStringLiteral("rename");
}

// [btfix11-618] three files with shared pieces. The first two are ticked, the second is unticked (whole, or without the piece
// it shares with the third), the torrent goes on without its row. The user writes over the second file in place, then
// adds the torrent again, with every file or with the first and the third. libtorrent writes its share of a shared piece into an unwanted file that was on
// the disk when it was unticked (not into its part file): the user's file must stay as it is byte for byte
void TstEngineRowless::ownFileWrittenOverNeighbourTicked()
{
    QFETCH(bool, whole);
    QFETCH(bool, askForIt);
    QFETCH(QString, then);
    QFETCH(QString, how);
    Env env(QStringLiteral("rowless-over%1%2%3").arg(int(whole)).arg(int(askForIt)).arg(then + how));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 3, 1024 * 1024);
    // a seeder without the piece the second and the third file share
    const QString part = env.root + QStringLiteral("/partial/") + kPack + QLatin1Char('/');
    for (int i = 0; i < 3; ++i) {
        QByteArray d = s.data.at(i);
        if (i == 1 && !whole) d.replace(d.size() - 100, 100, QByteArray(100, 'x'));
        writeFile(part + s.names.at(i), d);
    }
    auto p = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeP"));
    QVERIFY(p->start());
    QString err;
    QCOMPARE(p->be->addTorrent(QString(), s.torrent, env.root + QStringLiteral("/partial"), false, {}, &err), s.id);
    QVERIFY(QTest::qWaitFor([&] { return p->be->snapshot(s.id).files.value(0).done == s.data.at(0).size(); }, 30000));
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = s.torrentFile;
    r.wantedFiles = {0, 1};
    const QString id = env.engine->download(r);
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0) b->ctl->addPeer(s.id, p->endpoint());
        const TorrentSnapshot sn = b->be->snapshot(s.id);
        return sn.files.value(0).done == s.data.at(0).size() && sn.files.value(1).done >= s.data.at(1).size() - (whole ? 0 : kPiece);
    }, 60000));
    QTest::qWait(3000);
    env.engine->setWantedFiles(id, {0});
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).state == TransferState::Completed; }, 30000));
    const QString file = fileOn(*b, s, 0), over = fileOn(*b, s, 1);
    QCOMPARE(b->be->snapshot(s.id).files.value(1).done == s.data.at(1).size(), whole);
    shareNow(*b->plugin, sharedList(whole ? QStringList{file, over} : QStringList{file}));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(b->be->snapshot(s.id).noRow);
    p.reset();
    // (long after the untick for the last two: libtorrent looked then whether a file is there, and never again)
    const QByteArray mine(QFileInfo(over).size(), 'U');
    if (!how.isEmpty()) QTest::qWait(8000);
    QVERIFY(QFileInfo::exists(over));
    if (how == QLatin1String("new")) {
        QVERIFY(QFile::remove(over));
        writeFile(over, mine);
    } else if (how == QLatin1String("rename")) {   // as an editor saves
        writeFile(over + QStringLiteral(".tmp"), mine);
        QVERIFY(QFile::remove(over) && QFile::rename(over + QStringLiteral(".tmp"), over));
    } else {
        QFile f(over);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QCOMPARE(f.write(mine), qint64(mine.size()));
    }
    QTest::qWait(3000);
    QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
    const QString again = download(env, a, *b, s, askForIt ? QList<int>() : QList<int>{0, 2});
    QTest::qWait(4000);
    const auto changed = [&](const QString &path) {
        const QByteArray now = bytesOf(path);
        qsizetype n = qAbs(now.size() - mine.size());
        for (qsizetype i = 0; i < qMin(now.size(), mine.size()); ++i) n += now.at(i) != mine.at(i);
        return n;
    };
    const qsizetype differs = changed(over);
    QStringList said;
    for (const QList<QVariant> &n : std::as_const(notices)) said << n.value(1).toString();
    qInfo() << "bytes of the user's file that changed:" << differs << "third file whole:" << fileComplete(*b, s, 2) << "the row says:"
            << QString(env.info(again).statusText) << said;
    QCOMPARE(differs, qsizetype(0));
    QVERIFY(fileComplete(*b, s, 0));
    QCOMPARE(fileComplete(*b, s, 2), whole);   // (else not downloaded, and the row says so)
    QCOMPARE(said.isEmpty(), false);
    QVERIFY(said.first().contains(s.names.at(1)));   // the file to move away is named
    if (then.isEmpty()) return;
    // the row said that the third file is not downloaded: the user ticks it in Select Files, again after a pause and a
    // resume and after a restart: the tick does not stay, the row says it again, once each time
    QStringList told;
    const auto listen = [&] {
        told.clear();
        return connect(env.engine.get(), &TransferService::downloadNotice, this, [&](const QString &, const QString &t) { told << t; });
    };
    for (int round = 0; round < 3; ++round) {
        if (round == 1) {
            env.engine->pause(again);
            QTest::qWait(1500);
            env.engine->resume(again);
            QTest::qWait(1500);
        } else if (round == 2) {
            restart(env, b, profile);
            shareNow(*b->plugin, sharedList({file}));
            QTest::qWait(3000);
        }
        const auto con = listen();
        env.engine->setWantedFiles(again, {0, 2});
        QTest::qWait(1000);
        b->ctl->addPeer(s.id, a.endpoint());
        QTest::qWait(7000);
        disconnect(con);
        qInfo() << "ticked in Select Files, round" << round << ": bytes changed" << changed(over) << "notices" << told.size() << "wanted"
                << b->be->snapshot(s.id).files.value(2).priority << QString(env.info(again).statusText);
        QCOMPARE(changed(over), qsizetype(0));
        QCOMPARE(told.size(), 1);
        QVERIFY(told.first().startsWith(s.names.at(1) + QStringLiteral(", ") + s.names.at(2)));
        QVERIFY(b->be->snapshot(s.id).files.value(2).priority == 0);
        QCOMPARE(env.info(again).state, TransferState::Completed);
    }
    // the way out: the user's file is moved away
    const QString away = env.root + QStringLiteral("/kept by the user.bin");
    QVERIFY(QFile::rename(over, away));
    const auto con = listen();
    env.engine->setWantedFiles(again, {0, 2});
    tick = 0;
    (void)QTest::qWaitFor([&] {
        if (tick++ % 100 == 0) b->ctl->addPeer(s.id, a.endpoint());
        return env.info(again).state == TransferState::Completed && fileComplete(*b, s, 2);
    }, 60000);
    QTest::qWait(6000);
    disconnect(con);
    // (libtorrent makes the second file again for its share of the piece: it holds only that; as in 6.17)
    qInfo() << "moved away: third file whole:" << fileComplete(*b, s, 2) << "bytes of the user's file changed:" << changed(away)
            << "at the second file's name:" << (QFileInfo::exists(over) ? QFileInfo(over).size() : -1) << "bytes, wanted"
            << b->be->snapshot(s.id).files.value(1).priority << QString(env.info(again).statusText) << told;
    QCOMPARE(changed(away), qsizetype(0));
    QVERIFY(fileComplete(*b, s, 2));
    QVERIFY(told.isEmpty());
}

void TstEngineRowless::writtenOverThenNeighbourSelected_data()
{
    QTest::addColumn<bool>("finished");
    QTest::addColumn<bool>("users");
    QTest::addColumn<int>("waitMs");
    QTest::addColumn<bool>("player");   // a player reads the first file of the running download
    QTest::newRow("the row finished, written over at once") << true << true << 0 << false;
    QTest::newRow("the row finished, 8 s later") << true << true << 8000 << false;
    QTest::newRow("it downloads, soon after") << false << true << 0 << false;
    QTest::newRow("it downloads, 8 s later") << false << true << 8000 << false;
    QTest::newRow("it downloads, a player reads") << false << true << 0 << true;
    QTest::newRow("its own file, at once") << true << false << 0 << false;
    QTest::newRow("it downloads, its own file, at once") << false << false << 0 << false;
}

// [btfix11-618] the same in one session, with its row (Select Files): the second file is unticked without the piece it
// shares with the third, the user writes over it, then ticks the third. The torrent's own file: the third is downloaded
void TstEngineRowless::writtenOverThenNeighbourSelected()
{
    QFETCH(bool, finished);
    QFETCH(bool, users);
    QFETCH(int, waitMs);
    QFETCH(bool, player);
    Env env(QStringLiteral("rowless-select%1%2%3%4").arg(int(finished)).arg(int(users)).arg(waitMs).arg(int(player)));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 3, 1024 * 1024);
    const QString part = env.root + QStringLiteral("/partial/") + kPack + QLatin1Char('/');
    for (int i = 0; i < 3; ++i) {
        QByteArray d = s.data.at(i);
        if (i == 1) d.replace(d.size() - 100, 100, QByteArray(100, 'x'));
        if (i == 0 && !finished) d.replace(0, 100, QByteArray(100, 'x'));   // (its first piece comes later)
        writeFile(part + s.names.at(i), d);
    }
    auto p = std::make_unique<BtNode>(env.root + QStringLiteral("/nodeP"));
    QVERIFY(p->start());
    QString err;
    QCOMPARE(p->be->addTorrent(QString(), s.torrent, env.root + QStringLiteral("/partial"), false, {}, &err), s.id);
    const qint64 first = s.data.at(0).size() - (finished ? 0 : kPiece);
    QVERIFY(QTest::qWaitFor([&] { return p->be->snapshot(s.id).files.value(0).done >= first; }, 30000));
    BtNode b(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b.start());
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    DownloadRequest r;
    r.uri = s.torrentFile;
    r.wantedFiles = {0, 1};
    const QString id = env.engine->download(r);
    int tick = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0) b.ctl->addPeer(s.id, p->endpoint());
        const TorrentSnapshot sn = b.be->snapshot(s.id);
        return sn.files.value(0).done >= first && sn.files.value(1).done >= s.data.at(1).size() - kPiece;
    }, 60000));
    QTest::qWait(3000);
    const QString over = fileOn(b, s, 1);
    if (!users) {   // unticked and ticked again at once
        env.engine->setWantedFiles(id, {0});
        env.engine->setWantedFiles(id, {0, 1});
        QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(s.id).files.value(1).priority > 0; }, 10000));
        QTest::qWait(1500);
        QVERIFY(b.be->snapshot(s.id).files.value(1).priority > 0);
        QVERIFY(QFileInfo::exists(over));
    }
    env.engine->setWantedFiles(id, {0});
    QVERIFY(QTest::qWaitFor([&] { return b.be->snapshot(s.id).files.value(1).priority == 0   // (snapshots come once a second)
                                         && (!finished || env.info(id).state == TransferState::Completed); }, 30000));
    p.reset();
    QTest::qWait(waitMs);
    const bool there = QFileInfo::exists(over);
    const QByteArray mine(there ? QFileInfo(over).size() : 700 * 1024, 'U');
    if (users) {
        QFile f(over);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QCOMPARE(f.write(mine), qint64(mine.size()));
    }
    if (users) QTest::qWait(waitMs ? 3000 : 1000);
    QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
    if (player) QVERIFY(b.be->setStreamPieces(s.id, {{0, 1000}}, false, 0));
    env.engine->setWantedFiles(id, {0, 2});
    tick = 0;
    (void)QTest::qWaitFor([&] {
        if (tick++ % 100 == 0) b.ctl->addPeer(s.id, a.endpoint());
        return env.info(id).state == TransferState::Completed && fileComplete(b, s, 2);
    }, users ? 15000 : 60000);
    QTest::qWait(2000);
    QStringList said;
    for (const QList<QVariant> &n : std::as_const(notices)) said << n.value(1).toString();
    const QByteArray now = bytesOf(over);
    qsizetype differs = qAbs(now.size() - mine.size());
    for (qsizetype i = 0; i < qMin(now.size(), mine.size()); ++i) differs += now.at(i) != mine.at(i);
    qInfo() << "there before" << there << "bytes of the user's file that changed:" << (users ? differs : -1) << "third file whole:" << fileComplete(b, s, 2)
            << "wanted:" << b.be->snapshot(s.id).files.value(2).priority << "the row says:" << QString(env.info(id).statusText) << said;
    if (users) QCOMPARE(differs, qsizetype(0));
    // (8 s later OctoMX had taken the unticked file off the disk, through an add that made libtorrent look again: the user's
    // new file would not be written into. Refused all the same: nothing tells it from a file that came in its place)
    const bool refused = users;
    if (refused) QVERIFY(said.value(0).startsWith(s.names.at(1) + QStringLiteral(", ") + s.names.at(2)));
    QCOMPARE(fileComplete(b, s, 2), !refused);
    QCOMPARE(b.be->snapshot(s.id).files.value(2).priority > 0, !refused);
    QCOMPARE(said.size(), refused ? 1 : 0);
    QVERIFY(fileComplete(b, s, 0));
    QCOMPARE(env.info(id).state, TransferState::Completed);
}

// [btfix11-618] a known limit of 6.18 (and of 6.17): the first and the third file finished, the second unticked but whole
// on the disk; the user writes over it and runs Verify File in the same session. The piece it shares with the third no
// longer hashes, the repair fetches it for the third file and libtorrent writes the second file's share too
void TstEngineRowless::writtenOverThenVerified()
{
    Env env(QStringLiteral("rowless-verified"));
    env.tuning.dropUnwanted = false;   // the unticked file stays on the disk
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 3, 1024 * 1024);
    BtNode b(env.root + QStringLiteral("/nodeB"));
    QVERIFY(b.start());
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, b, s, {});
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).state == TransferState::Completed; }, 60000));
    env.engine->setWantedFiles(id, {0, 2});
    QTest::qWait(3000);
    const QString over = fileOn(b, s, 1);
    QVERIFY(QFileInfo::exists(over));
    QCOMPARE(b.be->snapshot(s.id).files.value(1).priority, 0);
    const QByteArray mine(QFileInfo(over).size(), 'U');
    {
        QFile f(over);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QCOMPARE(f.write(mine), qint64(mine.size()));
    }
    QTest::qWait(3000);
    QVERIFY(env.engine->verifyDownload(id));
    // (two finished torrents hang up, and libtorrent may dial again only after 60 s: until the repair wrote, 150 s at most)
    const auto differing = [&] {
        const QByteArray now = bytesOf(over);
        qsizetype n = qAbs(now.size() - mine.size());
        for (qsizetype i = 0; i < qMin(now.size(), mine.size()); ++i) n += now.at(i) != mine.at(i);
        return n;
    };
    QElapsedTimer waited;
    waited.start();
    int tick = 0;
    (void)QTest::qWaitFor([&] {
        if (tick++ % 100 == 0) b.ctl->addPeer(s.id, a.endpoint());
        return tick % 20 == 0 && differing() > 0;
    }, 150000);
    const qint64 ms = waited.elapsed();
    QTest::qWait(2000);
    const qsizetype differs = differing();
    qInfo() << "Verify File: after" << ms << "ms, bytes of the user's file that changed:" << differs << "third file whole:" << fileComplete(b, s, 2)
            << "the row says:" << QString(env.info(id).statusText);
    QVERIFY(fileComplete(b, s, 0));
    QEXPECT_FAIL("", "known limit of 6.18: Verify File repairs a piece shared with an unticked file the user wrote over", Continue);
    QCOMPARE(differs, qsizetype(0));
}

// [i77c-618] a row takes up the torrent that went on without its row and ticks a file it never had: whether that file
// is the torrent's own is asked of the backend's thread (askForeignFiles), whose answer comes 6 s late here. The row
// starts its torrent a second time meanwhile (the torrent left the session behind its back; the row adds it again): it
// is not completed with the files it had (6.18 r3 forgot the question at the second start), it waits for an answer,
// then downloads the file and completes with it
void TstEngineRowless::pauseWhileItsFilesAreAsked()
{
#ifndef MX_TEST_HOOKS
    QSKIP("BtPlugin::setForeignAnswerDelayForTests is in builds with MX_TEST_HOOKS only");
#else
    Env env(QStringLiteral("rowless-ask-again"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 3, 1024 * 1024);
    const QString profile = env.root + QStringLiteral("/nodeB");
    BtNode b(profile);
    QVERIFY(b.start());
    env.engineUp(b.be, b.plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString id = download(env, a, b, s, {1});
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(b, s, 1); }, 30000));
    shareNow(*b.plugin, sharedList({fileOn(b, s, 1)}));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(b.be->snapshot(s.id).noRow);
    QTest::qWait(1000);
    static_cast<mx::bt::BtPlugin *>(b.plugin.get())->setForeignAnswerDelayForTests(6000);
    DownloadRequest r;
    r.uri = s.torrentFile;
    r.wantedFiles = {0, 1};
    auto *bp = static_cast<mx::bt::BtPlugin *>(b.plugin.get());
    const int asksBefore = bp->foreignAsksForTests();
    const QString again = env.engine->download(r);
    QVERIFY(!again.isEmpty());
    QTest::qWait(300);
    qInfo("the first take-up asked about its files %d time(s)", bp->foreignAsksForTests() - asksBefore);
    QCOMPARE(bp->foreignAsksForTests() - asksBefore, 1);   // [i77c-618] review L4: once
    b.be->removeTorrent(s.id, false);   // behind the row's back: it starts its torrent again
    QVERIFY(QTest::qWaitFor([&] { return !b.be->torrents().contains(s.id); }, 10000));
    QVERIFY2(QTest::qWaitFor([&] { return QString(env.info(again).statusText).contains(QLatin1String("removed")); }, 10000),
             qPrintable(QString(env.info(again).statusText)));
    env.engine->resume(again);   // the user's Resume: the row adds its torrent again
    bool earlyComplete = false;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 4500) {
        earlyComplete = earlyComplete || env.info(again).state == TransferState::Completed;
        QTest::qWait(50);
    }
    qInfo("while the answer is out: in the session again %d, the row completed %d", int(b.be->torrents().contains(s.id)),
          int(earlyComplete));
    QVERIFY2(!earlyComplete, "the row completed with the files it had while its question was out");
    int tick = 0;
    QVERIFY2(QTest::qWaitFor([&] {
        if (tick++ % 100 == 0 && b.be->torrents().contains(s.id)) b.ctl->addPeer(s.id, a.endpoint());
        return env.info(again).state == TransferState::Completed;
    }, 120000), qPrintable(QString(env.info(again).statusText)));
    QVERIFY2(fileComplete(b, s, 0), "the file it ticked was not downloaded");
#endif
}

// rev2-611: a finished torrent below <incomplete>/Streams (the folder the stream clean-up empties), its files shared and
// its row removed with the files kept: it does not go on without its row there (it leaves with its row), also after a
// restart
void TstEngineRowless::notBelowStreams()
{
    Env env(QStringLiteral("rowless-streams"));
    BtNode a(env.root + QStringLiteral("/nodeA"));
    QVERIFY(a.start());
    const Swarm s = makeSwarm(env, a, 2, 1024 * 1024);
    const QString profile = env.root + QStringLiteral("/nodeB");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QString cache = QDir(env.engine->streamCacheRoot()).filePath(QStringLiteral("d0123456789abcdef"));
    const QString id = download(env, a, *b, s, {}, cache);
    QVERIFY(QTest::qWaitFor([&] { return fileComplete(*b, s, 0) && fileComplete(*b, s, 1); }, 30000));
    const QString f0 = fileOn(*b, s, 0), f1 = fileOn(*b, s, 1);
    QVERIFY(QDir::cleanPath(f0).startsWith(QDir::cleanPath(env.engine->streamCacheRoot()) + QLatin1Char('/')));
    shareNow(*b->plugin, sharedList({f0, f1}));
    env.engine->removeDownload(id, FileRemoval::Keep);
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY2(QTest::qWaitFor([&] { return !b->be->torrents().contains(s.id); }, 30000), "it goes on without its row below Streams");
    restart(env, b, profile);
    shareNow(*b->plugin, sharedList({f0, f1}));
    QTest::qWait(1500);
    QVERIFY(env.engine->downloads().isEmpty());
    QVERIFY(!b->be->torrents().contains(s.id));
}
#endif

// ---- a profile of 6.10 (see the head of the file). What the user had stays: the rows removed there stay removed
// (their torrents left with them, there is nothing to seed with), a row whose torrent fell back to the part file and
// a row that fetches the metadata of a torrent for its promotion keep their torrents, and no row comes that was not
// there
void TstEngineRowless::from610()
{
    const QString make = qEnvironmentVariable("MX_ROWLESS_610_MAKE"), check = qEnvironmentVariable("MX_ROWLESS_610");
    if (make.isEmpty() && check.isEmpty())
        QSKIP("set MX_ROWLESS_610_MAKE (a build of 6.10) or MX_ROWLESS_610 (this one): build/rowless610.sh");
    constexpr qint64 P = hash::Ed2kHasher::PartSize;
    Env env(QStringLiteral("rowless-610"), false, /*keep*/ true);
    const QString profile = env.root + QStringLiteral("/nodeB");
    const QString idsFile = env.root + QStringLiteral("/made.json");
    if (!make.isEmpty()) {
        BtNode a(env.root + QStringLiteral("/nodeA"));
        QVERIFY(a.start());
        const Swarm s = makeSwarm(env, a, 2, 1024 * 1024);
        BtNode b(profile);
        QVERIFY(b.start());
        auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        auto *links = env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
        env.settings.setValue(QString(keys::transfers::MetadataTimeoutSec), 1);
        env.engineUp(b.be, b.plugin.get());
        struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
        // finished rows removed with their files kept, the files shared: 6.10 takes the torrent out with its row
        const QString removed = download(env, a, b, s, {});
        QCOMPARE(env.info(removed).state, TransferState::Completed);
        QVERIFY(QTest::qWaitFor([&] { return fileComplete(b, s, 0) && fileComplete(b, s, 1); }, 30000));
        shareNow(*b.plugin, sharedList({fileOn(b, s, 0), fileOn(b, s, 1)}));
        env.engine->removeDownload(removed, FileRemoval::Keep);
        QVERIFY(QTest::qWaitFor([&] { return !b.be->torrents().contains(s.id); }, 30000));
        // a torrent nobody serves, its row fell back to the part file (an HTTP source, slow)
        const QByteArray fdata = randomBytes(40 * 1024 * 1024 + 11, 61);
        const QString fbt = QStringLiteral("6161616161616161616161616161616161616161");
        SourceConfig fc;
        fc.data = fdata;
        fc.bytesPerSec = 512 * 1024;   // in progress when OctoMX stops (a slower one times out its requests)
        const SearchSource fs = http->addSource(QStringLiteral("https://mirror.invalid/fallback.bin"), fc);
        DownloadRequest fr;
        fr.uri = QStringLiteral("magnet:?xt=urn:btih:%1&dn=fallback.bin").arg(fbt);
        fr.name = QStringLiteral("fallback.bin");
        fr.size = fdata.size();
        fr.hashes.sha1 = QCryptographicHash::hash(fdata, QCryptographicHash::Sha1);
        fr.sources = {fs};
        const QString fallback = env.engine->download(fr);
        QVERIFY2(QTest::qWaitFor([&] { return env.engine->debugInfo(fallback).value(QStringLiteral("store")).toString() == QLatin1String("part"); }, 30000),
                 qPrintable(env.engine->debugInfo(fallback).value(QStringLiteral("store")).toString()));
        QVERIFY(b.be->torrents().contains(fbt));
        // an eD2k download that learned the identity of a torrent nobody serves: fetching its metadata to be promoted
        const QByteArray pdata = randomBytes(4 * P + 99, 62);
        const QString pbt = QStringLiteral("6262626262626262626262626262626262626262");
        ed->hashSetOnFind << qMakePair(P, ed2kParts(pdata));
        SourceConfig pc;
        pc.data = pdata;
        pc.bytesPerSec = 512 * 1024;
        const SearchSource ps = ed->addSource(QStringLiteral("ed2k://promoting"), pc, QStringLiteral("30.0.0.2:4662"));
        DownloadRequest pr;
        pr.name = QStringLiteral("promoting.bin");
        pr.size = pdata.size();
        pr.hashes = hashesOf(pdata, 2);
        pr.sources = {ps};
        const QString promoting = env.engine->download(pr);
        QVERIFY(QTest::qWaitFor([&] { return env.info(promoting).done > 0; }, 30000));
        FileHashes all = pr.hashes;
        all.btih = QByteArray::fromHex(pbt.toLatin1());
        links->emitHashLinks(pr.hashes, all, pdata.size());
        QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(pbt); }, 10000));
        QTest::qWait(1500);
        QCOMPARE(env.engine->downloads().size(), 2);
        QCOMPARE(b.be->torrents().size(), 2);
        QVERIFY(writeJsonFile(idsFile, QJsonObject{{QStringLiteral("removed"), s.id}, {QStringLiteral("fallback"), fbt},
                                                   {QStringLiteral("promoting"), pbt}}));
        return;
    }
#ifndef MX_BT_ROWLESS
    QFAIL("checked with 6.11 only");
#else
    const QJsonObject ids = QJsonDocument::fromJson(bytesOf(idsFile)).object();
    const QString removedId = ids.value(QStringLiteral("removed")).toString(), fbt = ids.value(QStringLiteral("fallback")).toString();
    const QString pbt = ids.value(QStringLiteral("promoting")).toString();
    QVERIFY2(!removedId.isEmpty() && !fbt.isEmpty() && !pbt.isEmpty(), "made.json of the 6.10 run");
    auto b = std::make_unique<BtNode>(profile);
    QVERIFY(b->start());
    env.engineUp(b->be, b->plugin.get());
    struct Down { Env &e; ~Down() { e.engineDown(true); } } down{env};
    const QStringList rows{QStringLiteral("fallback.bin"), QStringLiteral("promoting.bin")};
    QCOMPARE(rowNames(env), rows);
    QVERIFY(!b->be->torrents().contains(removedId));
    QVERIFY(b->be->torrents().contains(fbt));
    QVERIFY(b->be->torrents().contains(pbt));
    QTest::qWait(3000);
    QCOMPARE(rowNames(env), rows);
    QVERIFY(!b->be->torrents().contains(removedId));
    QVERIFY(b->be->torrents().contains(fbt) && b->be->torrents().contains(pbt));
    for (const QString &t : {fbt, pbt})
        QVERIFY(!b->be->snapshot(t).noRow);
    restart(env, b, profile);
    QCOMPARE(rowNames(env), rows);
    QVERIFY(!b->be->torrents().contains(removedId));
#endif
}

QTEST_MAIN(TstEngineRowless)
#include "tst_engine_rowless.moc"
