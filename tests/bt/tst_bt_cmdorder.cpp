// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX [i77c-618]: the commands of the window's thread reach the BitTorrent session's worker in the order it gave
// them. The removal of a private torrent whose files stay waits until the note of those files is on the disk (a synced
// write, on a thread of its own since 6.18: seconds on a busy disk); every command given after it waits behind it, and
// so an add of the same torrent right after the removal keeps the commands that follow it (Download::startTorrent adds
// paused and resumes at once), and a removal never overtakes an add given before it. A write of the notes that fails
// holds only the removals (as 6.17 did): the session's other commands go on. A slow disk is made with sync_waits.h.
#include "bt_test_util.h"
#include "bt_common.h"        // failWritesForTest
#include "bt_plugin_impl.h"   // knownForTests (MX_TEST_HOOKS)
#include "sync_waits.h"

#include <QtCore/QRegularExpression>
#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMutex>
#include "mx/file_fate.h"   // [btfix10-618] the drive's identity

#include <libtorrent/create_torrent.hpp>

using namespace bttest;

#ifdef MX_TEST_HOOKS
namespace {

constexpr int kPiece = 16384;
constexpr int kSyncMs = 1500;   // each sync of the program this much longer while the disk is slow

struct SlowDisk {
    explicit SlowDisk(int ms) { syncwaits::extraDelayMs() = ms; }
    ~SlowDisk() { syncwaits::extraDelayMs() = 0; }
};

struct Made {
    QString id;
    QByteArray torrent;
    QString save;
    QStringList files;   // absolute, in the torrent's order
};

// a torrent of the files `names` below save/top, written first; priv: the private flag
Made makeData(const QString &save, const QString &top, const QList<QPair<QString, qint64>> &names, bool priv, quint32 seed)
{
    Made m;
    m.save = save;
    const QString root = save + QLatin1Char('/') + top;
    for (int i = 0; i < names.size(); ++i) {
        const QString p = root + QLatin1Char('/') + names.at(i).first;
        makeFile(p, names.at(i).second, seed + quint32(i));
        m.files << QFileInfo(p).absoluteFilePath();
    }
    std::sort(m.files.begin(), m.files.end());
    lt::create_torrent ct(mxtest::torrentFiles(QDir::toNativeSeparators(root).toStdString()), kPiece, lt::create_torrent::v1_only);
    ct.set_priv(priv);
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(save).toStdString());
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    m.torrent = QByteArray(out.data(), int(out.size()));
    m.id = infoHashOf(m.torrent);
    return m;
}

mx::bt::BtPlugin *implOf(const Node &n) { return static_cast<mx::bt::BtPlugin *>(n.plugin.get()); }

QString add(Node &n, const Made &m, bool paused)
{
    QString err;
    const QString id = n.be->addTorrent(QString(), m.torrent, m.save, paused, {}, &err);
    if (id != m.id)
        qWarning("add failed: %s", qPrintable(err));
    return id;
}

// its first file complete on the disk as the torrent knows it (a private torrent whose first file is noted when it
// leaves the session)
bool firstFileComplete(const Node &n, const QString &id)
{
    const mx::TorrentSnapshot sn = n.snap(id);
    return sn.hasMetadata && !sn.files.isEmpty() && sn.files.first().size > 0 && sn.files.first().done == sn.files.first().size;
}

// a private torrent of two files whose second one is missing (the first ends at a piece's end: complete by itself): its
// first file is noted when it leaves with its files
Made privatePack(const QString &root, quint32 seed)
{
    const Made m = makeData(root + QStringLiteral("/data"), QStringLiteral("Sample Pack %1").arg(seed),
                            {{QStringLiteral("part one.bin"), 6 * kPiece}, {QStringLiteral("part two.bin"), 5 * kPiece + 7}}, true, seed);
    QFile::remove(m.files.at(1));
    return m;
}

mx::SharedFile sharedOne(const QString &path)
{
    mx::SharedFile f;
    f.path = path;
    f.name = QFileInfo(path).fileName();
    f.size = QFileInfo(path).size();
    return f;
}

// the list is taken (its paths known): the state the next rows start from
bool listTaken(int ms = 20000)
{
    return QTest::qWaitFor([] { return mx::btListsWaitingForTests() == 0; }, ms);
}

// a finished torrent of one file (not private), in the session
Made seededOne(Node &n, const QString &root, quint32 seed)
{
    const Made m = makeData(root + QStringLiteral("/data"), QStringLiteral("Sample Show %1").arg(seed),
                            {{QStringLiteral("Sample Show %1.bin").arg(seed), 5 * kPiece + 11}}, false, seed);
    add(n, m, false);
    if (!QTest::qWaitFor([&] { return n.snap(m.id).finished && n.snap(m.id).hasMetadata; }, 30000))
        qWarning("not finished");
    return m;
}

} // namespace

class TstBtCmdOrder : public QObject {
    Q_OBJECT
private slots:
    void cleanup()
    {
        syncwaits::extraDelayMs() = 0;
        mx::bt::failWritesForTest(QString(), 0);
        mx::bt::BtPlugin::setSlowPathsForTests(0);
    }
    void readdWhileItsNoteIsWrittenTakesItsCommands();
    void removalNeverOvertakesAnAddBeforeIt();
    void notesThatCannotBeWrittenHoldOnlyTheRemovals();
    void stopWhileTheNotesAreWrittenWaitsForNothing();
    void keepRightAfterTheListThatSharesIt();
    void keepRightAfterTheListThatUnsharesIt();
    void unshareStopsARowlessTorrentAtOnce();
    void unsharedWhileANamesakeWaitsServesNothing();
    void shareSpelledThroughALinkEndsNothing();
    void folderBackWhileANamesakeWaitsServesNothing_data();   // [btfix10-618] the orders
    void folderBackWhileANamesakeWaitsServesNothing();
    void pausedWhileItsFolderIsAwayStaysPaused();   // [btfix11-618]
    void unsharedDuringARenameStaysStopped();      // [btfix11-618] the six rows below: a stop, and a note that would run it
    void unsharedAndItsPathChanges_data();
    void unsharedAndItsPathChanges();
    void unsharedFoundRunningIsStopped();
    void seedingOffAtItsEndAsBefore();
    void renamedThenUnshared_data();
    void renamedThenUnshared();
    void lastWordBeforeItsAdd_data();
    void lastWordBeforeItsAdd();
    void seedLimitRaisedAfterAPause();
    void queuedAtTheCloseQueuedAgain();
    void killedEarlyQueuedAgain_data();
    void killedEarlyQueuedAgain();
    void queuedWithADamagedFile_data();
    void queuedWithADamagedFile();
    void checkOfAQueuedOne_data();
    void checkOfAQueuedOne();
    void writtenOverIsForeign();
    void notesRunNothingStopped_data();
    void notesRunNothingStopped();
    void pausedSeedingDuringAListHold();
    void checkOfAPausedOneOverAListHold();
    void heldForTheListServesNothing_data();   // [btfix11-618] (M) Verify File and a resume during its check; (L) the I2P switch
    void heldForTheListServesNothing();
};

// the reviewer's case: a private torrent removed with its files kept, added again at once paused and resumed (as a row
// that takes it up does): the resume reaches the add, the torrent runs
void TstBtCmdOrder::readdWhileItsNoteIsWrittenTakesItsCommands()
{
    const QString root = freshDir(QStringLiteral("cmdorder-readd"));
    const Made p = privatePack(root, 11);
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QCOMPARE(add(a, p, false), p.id);
    QVERIFY(QTest::qWaitFor([&] { return firstFileComplete(a, p.id); }, 30000));
    {
        const SlowDisk slow(kSyncMs);
        a.be->removeTorrent(p.id, false);
        QCOMPARE(add(a, p, true), p.id);
        a.be->resumeTorrent(p.id);
        // the note on the disk, the removal made, the add since in libtorrent and its reports here (the first snapshot
        // of the add is the facade's own)
        QTest::qWait(3 * kSyncMs + 3000);
    }
    // asked of libtorrent itself (the snapshot here may lag: see the report of i77c-618)
    const bool runs = QTest::qWaitFor([&] { return implOf(a)->runsForTests(p.id); }, 30000);
    const mx::TorrentSnapshot sn = a.snap(p.id);
    qInfo("the add since: running in libtorrent %d; its snapshot here: paused %d, state %d", int(runs), int(sn.paused), int(sn.state));
    QVERIFY2(runs, "the resume given after the add did not reach it: the torrent stays paused in libtorrent while its row runs");
    a.plugin->stop();
}

// a removal given after an add that waits behind the note of another private torrent: the add is not followed by
// nothing (a torrent the user removed coming back)
void TstBtCmdOrder::removalNeverOvertakesAnAddBeforeIt()
{
    const QString root = freshDir(QStringLiteral("cmdorder-remove"));
    const Made p = privatePack(root, 21);
    const Made q = makeData(root + QStringLiteral("/data"), QStringLiteral("Sample Show"), {{QStringLiteral("episode.bin"), 4 * kPiece + 9}},
                            false, 31);
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QCOMPARE(add(a, p, false), p.id);
    QVERIFY(QTest::qWaitFor([&] { return firstFileComplete(a, p.id); }, 30000));
    {
        const SlowDisk slow(kSyncMs);
        a.be->removeTorrent(p.id, false);   // waits for the note of its first file
        QCOMPARE(add(a, q, false), q.id);
        a.be->removeTorrent(q.id, false);
        QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(p.id); }, 30000));
    }
    QTest::qWait(1500);   // what the worker did with the add, if it came last
    const bool known = implOf(a)->knownForTests(q.id);
    qInfo("the torrent removed after its add: in the session %d, listed %d", int(known), int(a.be->torrents().contains(q.id)));
    QVERIFY2(!known, "the removal overtook the add before it: the torrent the user removed is in the session");
    QVERIFY(!a.be->torrents().contains(q.id));
    a.plugin->stop();
}

// the notes cannot be written (failWritesForTest: as a file held open by another program on Windows): the removal waits
// for them and is tried again every 5 s,
// the commands for other torrents go meanwhile; once the notes can be written the removal is made
void TstBtCmdOrder::notesThatCannotBeWrittenHoldOnlyTheRemovals()
{
    const QString root = freshDir(QStringLiteral("cmdorder-failing"));
    const Made p = privatePack(root, 41);
    const Made q = makeData(root + QStringLiteral("/data"), QStringLiteral("Sample Show"), {{QStringLiteral("episode.bin"), 4 * kPiece + 9}},
                            false, 51);
    const QString prof = root + QStringLiteral("/a");
    Node a(prof);
    a.create();
    QVERIFY(a.start());
    QCOMPARE(add(a, p, false), p.id);
    QCOMPARE(add(a, q, false), q.id);
    QVERIFY(QTest::qWaitFor([&] { return firstFileComplete(a, p.id) && a.snap(q.id).finished && !a.snap(q.id).paused; }, 30000));
    const QString notes = prof + QStringLiteral("/bt/private-files.json");
    QVERIFY(!QFileInfo::exists(notes));
    mx::bt::failWritesForTest(QStringLiteral("/private-files.json"), 1000);
    a.be->removeTorrent(p.id, false);
    QTest::qWait(300);
    a.be->pauseTorrent(q.id);
    const bool pausedSoon = QTest::qWaitFor([&] { return a.snap(q.id).paused; }, 4000);
    const bool stillThere = implOf(a)->knownForTests(p.id);
    qInfo("while the notes cannot be written: the other torrent paused %d, the private one still in the session %d", int(pausedSoon),
          int(stillThere));
    QVERIFY2(pausedSoon, "a command for another torrent waited for the notes that cannot be written");
    QVERIFY2(stillThere, "the private torrent left before the note of its files was on the disk");
    mx::bt::failWritesForTest(QStringLiteral("/private-files.json"), 0);
    QVERIFY2(QTest::qWaitFor([&] { return !implOf(a)->knownForTests(p.id); }, 15000), "the removal was not made once the notes could be written");
    QVERIFY(QFileInfo(notes).isFile());
    a.plugin->stop();
}

// stopSoon() (a network switched off during the session) while the note of a private torrent's files is being written
// on a slow disk: the window's thread does not wait for the write; the removal, the stop and a start given after it
// follow the write in their order (the torrent gone, the session online again)
void TstBtCmdOrder::stopWhileTheNotesAreWrittenWaitsForNothing()
{
    const QString root = freshDir(QStringLiteral("cmdorder-stop"));
    const Made p = privatePack(root, 61);
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QCOMPARE(add(a, p, false), p.id);
    QVERIFY(QTest::qWaitFor([&] { return firstFileComplete(a, p.id); }, 30000));
    qint64 stopMs = 0;
    {
        const SlowDisk slow(kSyncMs);
        a.be->removeTorrent(p.id, false);
        QTest::qWait(100);   // the write of the note runs
        QElapsedTimer t;
        t.start();
        a.plugin->stopSoon();
        stopMs = t.elapsed();
        a.plugin->start();
        QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(p.id); }, 30000));
    }
    const bool online = QTest::qWaitFor([&] { return a.plugin->status().state == mx::ConnState::Connected; }, 30000);
    qInfo("the stop while the note was written took %lld ms on the window's thread; online again %d", stopMs, int(online));
    QVERIFY2(stopMs < kSyncMs / 3, "the stop waited for the write of the notes");
    QVERIFY(online);
    QVERIFY(!implOf(a)->knownForTests(p.id));
    QVERIFY(QFileInfo::exists(root + QStringLiteral("/a/bt/private-files.json")));
    a.plugin->stop();
}

// [i77c-618] the engine asks keepWithoutRow right after the library pushed a list (the user removes a finished row,
// "keep", just after its file was shared): the answer is that of the newest list, also while that list waits for the
// real paths of its files (here 2 s per path, a slow disk), not that of the list taken before it
void TstBtCmdOrder::keepRightAfterTheListThatSharesIt()
{
    const QString root = freshDir(QStringLiteral("cmdorder-keepnew"));
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    const Made m = seededOne(a, root, 71);
    a.plugin->setSharedFiles({});
    QVERIFY(listTaken());
    mx::bt::BtPlugin::setSlowPathsForTests(2000000);
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    const bool waits = mx::btListsWaitingForTests() > 0;
    const bool kept = a.be->keepWithoutRow(m.id);
    qInfo("right after the list that shares its file (the list waits for the disk %d): kept without its row %d", int(waits), int(kept));
    QVERIFY2(kept, "the answer was that of the list before");
    mx::bt::BtPlugin::setSlowPathsForTests(0);
    QVERIFY(listTaken());
    QTest::qWait(1000);
    QVERIFY(a.snap(m.id).noRow);
    QVERIFY2(a.snap(m.id).notSeeding.isEmpty(), qPrintable(a.snap(m.id).notSeeding));
    a.plugin->stop();
}

// the other way: the newest list no longer has the file (the user unshared it a moment ago): not kept, also while the
// list waits for the disk (another file of it is not known yet)
void TstBtCmdOrder::keepRightAfterTheListThatUnsharesIt()
{
    const QString root = freshDir(QStringLiteral("cmdorder-keepgone"));
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    const Made m = seededOne(a, root, 72);
    const QString other = root + QStringLiteral("/other/Sample Lecture.bin");
    makeFile(other, 40000, 9);
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    mx::bt::BtPlugin::setSlowPathsForTests(2000000);
    a.plugin->setSharedFiles({sharedOne(other)});
    const bool kept = a.be->keepWithoutRow(m.id);
    qInfo("right after the list that unshares its file: kept without its row %d", int(kept));
    QVERIFY2(!kept, "kept for a file the user unshared");
    mx::bt::BtPlugin::setSlowPathsForTests(0);
    QVERIFY(listTaken());
    a.plugin->stop();
}

// a torrent that went on without its row stops giving its file at once when the user unshares it: the list that drops
// the file waits 10 s per path for the disk (another file of it is not known yet), the torrent does not wait for that (its
// snapshot says so within a few of its updates)
void TstBtCmdOrder::unshareStopsARowlessTorrentAtOnce()
{
    const QString root = freshDir(QStringLiteral("cmdorder-unshare"));
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    const Made m = seededOne(a, root, 73);
    const QString other = root + QStringLiteral("/other/Sample Lecture.bin");
    makeFile(other, 40000, 10);
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QVERIFY(a.be->keepWithoutRow(m.id));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(m.id).noRow; }, 10000));
    mx::bt::BtPlugin::setSlowPathsForTests(10000000);   // (a loaded machine: the stop is judged well inside it)
    QElapsedTimer t;
    t.start();
    a.plugin->setSharedFiles({sharedOne(other)});
    const bool stopped = QTest::qWaitFor([&] {
        return !a.be->torrents().contains(m.id) || !a.snap(m.id).notSeeding.isEmpty();
    }, 10000);
    const qint64 ms = t.elapsed();
    const bool waited = mx::btListsWaitingForTests() > 0;
    qInfo("unshared: the torrent without its row stopped %d after %lld ms (the list still waits for the disk %d)", int(stopped), ms, int(waited));
    QVERIFY(stopped);
    QVERIFY2(waited && ms < 8000, "it gave the unshared file until the list's paths were known");
    mx::bt::BtPlugin::setSlowPathsForTests(0);
    QVERIFY(listTaken());
    a.plugin->stop();
}

// [i77c-618] the user unshares a file while a file of the same name in another folder is newly shared, whose real path
// the disk tells in 5 s: until then it may be the same file under another spelling. Its torrent is held: a second node
// gets 0 bytes of it in that window, and nothing ends; when the list is taken it stops, as the list says
void TstBtCmdOrder::unsharedWhileANamesakeWaitsServesNothing()
{
    const QString root = freshDir(QStringLiteral("cmdorder-namesake"));
    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    const Made m = seededOne(a, root, 74);
    const QString namesake = root + QStringLiteral("/other/") + QFileInfo(m.files.first()).fileName();
    makeFile(namesake, 5 * kPiece + 11, 11);   // [i77c-618] review M1: of its size (another size holds nothing)
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QTest::qWait(500);   // its file noted as shared by the session (a status after the list)
    QVERIFY(implOf(a)->runsForTests(m.id));
    const qint64 upBefore = a.snap(m.id).uploadedBytes;
    mx::bt::BtPlugin::setSlowPathsForTests(5000000);
    QElapsedTimer t;
    t.start();
    a.plugin->setSharedFiles({sharedOne(namesake)});
    const bool held = QTest::qWaitFor([&] { return !implOf(a)->runsForTests(m.id); }, 2000);
    QString err;
    QCOMPARE(b.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/b-data"), false, {}, &err), m.id);
    b.ctl->addPeer(m.id, a.endpoint());
    while (t.elapsed() < 4000 && b.snap(m.id).totalDone == 0)
        QTest::qWait(100);
    const qint64 got = b.snap(m.id).totalDone, ms = t.elapsed();
    const bool waited = mx::btListsWaitingForTests() > 0;
    qInfo("unshared while a file of the same name waits for the disk: held %d, the other node got %lld bytes in %lld ms (the list "
          "still waits %d)", int(held), got, ms, int(waited));
    QVERIFY2(waited, "the window was not tested: the list was taken already");
    QCOMPARE(got, qint64(0));
    QVERIFY(held);
    QVERIFY2(a.be->torrents().contains(m.id) && a.snap(m.id).notSeeding.isEmpty(), "ended or stopped on a guess");
    mx::bt::BtPlugin::setSlowPathsForTests(0);
    QVERIFY(listTaken());
    QVERIFY2(QTest::qWaitFor([&] { return !a.snap(m.id).notSeeding.isEmpty(); }, 10000), "the list unshared it: it was not stopped");
    QVERIFY(!implOf(a)->runsForTests(m.id));
    QTest::qWait(1000);
    QCOMPARE(b.snap(m.id).totalDone, qint64(0));
    QCOMPARE(a.snap(m.id).uploadedBytes, upBefore);
    a.plugin->stop();
    b.plugin->stop();
}

// [i77c-618] the share changed to a spelling through a link (the same file, a folder link): the list waits 8 s for the
// disk. The torrent that seeds it without its row is held meanwhile, nothing ends; when the list is taken it gives the
// file again (a second node downloads it whole)
void TstBtCmdOrder::shareSpelledThroughALinkEndsNothing()
{
#ifdef Q_OS_WIN
    QSKIP("a folder link is made with the shell on Windows");
#else
    const QString root = freshDir(QStringLiteral("cmdorder-link"));
    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    const Made m = seededOne(a, root, 75);
    const QString folder = QFileInfo(m.files.first()).absolutePath();
    QVERIFY(QFile::link(folder, root + QStringLiteral("/linked")));
    const QString spelled = root + QStringLiteral("/linked/") + QFileInfo(m.files.first()).fileName();
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QVERIFY(a.be->keepWithoutRow(m.id));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(m.id).noRow; }, 10000));
    mx::bt::BtPlugin::setSlowPathsForTests(8000000);
    a.plugin->setSharedFiles({sharedOne(spelled)});
    const bool held = QTest::qWaitFor([&] { return !implOf(a)->runsForTests(m.id); }, 2000);
    QTest::qWait(1000);
    const bool waited = mx::btListsWaitingForTests() > 0;
    const bool there = a.be->torrents().contains(m.id) && a.snap(m.id).noRow && a.snap(m.id).notSeeding.isEmpty();
    qInfo("the share spelled through a link, the list waiting for the disk %d: held %d, still there and not stopped %d", int(waited),
          int(held), int(there));
    QVERIFY(waited);
    QVERIFY(held);
    QVERIFY2(there, "the torrent ended or stopped on a guess");
    mx::bt::BtPlugin::setSlowPathsForTests(0);
    QVERIFY(listTaken());
    QVERIFY2(QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 10000), "it did not give its file again");
    QVERIFY(a.snap(m.id).noRow && a.snap(m.id).notSeeding.isEmpty());
    QString err;
    QCOMPARE(b.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/b-data"), false, {}, &err), m.id);
    b.ctl->addPeer(m.id, a.endpoint());
    QVERIFY2(QTest::qWaitFor([&] { return b.snap(m.id).finished; }, 30000), qPrintable(b.snap(m.id).statusText));
    a.plugin->stop();
    b.plugin->stop();
#endif
}

// [i77c-618] two holds on one torrent: held at the start because its folder is away (6.18), and unshared while a file of
// the same name waits for the disk (15 s here). The folder comes back inside that wait: the torrent is added held, a
// second node gets 0 bytes of it; when the list is taken it stops, as the list says
// [btfix10-618] the orders: "list, then folder" (the list waits, then the folder comes back: the regression of the one
// gate, the end of the upload hold made it auto-managed and libtorrent ran it); "folder, then list" (the folder back and
// its torrent added first, the list waits after it); "proof running" (the drive noted for its data is another one: its
// files are proven while the list waits, the proof held 3 s)
void TstBtCmdOrder::folderBackWhileANamesakeWaitsServesNothing_data()
{
    QTest::addColumn<int>("order");
    QTest::newRow("list, then folder") << 0;
    QTest::newRow("folder, then list") << 1;
    QTest::newRow("proof running") << 2;
}

void TstBtCmdOrder::folderBackWhileANamesakeWaitsServesNothing()
{
    QFETCH(int, order);
    const QString root = freshDir(QStringLiteral("cmdorder-folderback-%1").arg(order));
    Made m;
    {
        Node a(root + QStringLiteral("/a"));
        a.create();
        QVERIFY(a.start());
        m = seededOne(a, root, 76);
        a.plugin->setSharedFiles({sharedOne(m.files.first())});
        QVERIFY(listTaken());
        QTest::qWait(1500);   // its file noted as shared in its record
        a.destroy();
    }
    const QString away = root + QStringLiteral("/data-away");
    QVERIFY(QDir().rename(m.save, away));
    if (order == 2) {   // the drive noted for its data: another one (its files are proven when the folder is back)
        const QString rec = root + QStringLiteral("/a/bt/torrents/") + m.id + QStringLiteral(".json");
        QFile rf(rec);
        QVERIFY(rf.open(QIODevice::ReadOnly));
        QVariantMap mm = QJsonDocument::fromJson(rf.readAll()).object().toVariantMap();
        rf.close();
        const QString noted = mm.value(QStringLiteral("dataDrive")).toString();
        const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
        if (noted.isEmpty() || kind.isEmpty()) QSKIP("no identity read for this drive here");
        mm.insert(QStringLiteral("dataDrive"), mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e"));
        QVERIFY(rf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        rf.write(QJsonDocument(QJsonObject::fromVariantMap(mm)).toJson());
        rf.close();
        qputenv("MX_TEST_PROOF_HOLD_MS", "3000");
    }
    struct Env { ~Env() { qunsetenv("MX_TEST_PROOF_HOLD_MS"); } } envBack;
    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    QVERIFY2(QTest::qWaitFor([&] { return !a.snap(m.id).folderWaiting.isEmpty(); }, 15000), "not held for its folder");
    mx::SharedFile listed = sharedOne(m.files.first());   // as the library still lists it (its size from the record)
    listed.size = 5 * kPiece + 11;
    a.plugin->setSharedFiles({listed});
    QVERIFY(listTaken());
    const qint64 upBefore = a.snap(m.id).uploadedBytes;
    const QString namesake = root + QStringLiteral("/other/") + QFileInfo(m.files.first()).fileName();
    makeFile(namesake, 40000, 12);
    if (order == 1) {   // the folder back first: its torrent added (its file still in the list), then the list waits
        QVERIFY(QDir().rename(away, m.save));
        QVERIFY(QTest::qWaitFor([&] { return a.snap(m.id).folderWaiting.isEmpty() && a.be->torrents().contains(m.id); }, 20000));
    }
    // (a held folder is looked at every 10 s: a rename that just missed a look is seen up to 10 s later, and the proof takes
    // its 3 s after it; the list waits longer than that)
    mx::bt::BtPlugin::setSlowPathsForTests(26000000);
    QElapsedTimer t;
    t.start();
    a.plugin->setSharedFiles({sharedOne(namesake)});
    if (order != 1)
        QVERIFY(QDir().rename(away, m.save));
    QString err;
    QCOMPARE(b.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/b-data"), false, {}, &err), m.id);
    const bool back = QTest::qWaitFor([&] { return a.snap(m.id).folderWaiting.isEmpty() && a.be->torrents().contains(m.id); }, 20000);
    b.ctl->addPeer(m.id, a.endpoint());
    const qint64 backMs = t.elapsed();
    while (t.elapsed() < backMs + 2500 && b.snap(m.id).totalDone == 0)
        QTest::qWait(100);
    const qint64 got = b.snap(m.id).totalDone;
    const bool waited = mx::btListsWaitingForTests() > 0;
    const bool runs = implOf(a)->runsForTests(m.id);
    qInfo("its folder back after %lld ms while a file of the same name waits for the disk: back %d, runs %d, the other node got %lld "
          "bytes (the list still waits %d)", backMs, int(back), int(runs), got, int(waited));
    QVERIFY(back);
    QVERIFY2(waited, "the window was not tested: the list was taken already");
    QCOMPARE(got, qint64(0));
    QVERIFY(!runs);
    mx::bt::BtPlugin::setSlowPathsForTests(0);
    QVERIFY(listTaken(45000));
    QVERIFY2(QTest::qWaitFor([&] { return !a.snap(m.id).notSeeding.isEmpty(); }, 10000), "the list unshared it: it was not stopped");
    QTest::qWait(1000);
    QCOMPARE(b.snap(m.id).totalDone, qint64(0));
    QCOMPARE(a.snap(m.id).uploadedBytes, upBefore);
    a.plugin->stop();
    b.plugin->stop();
}

// [btfix11-618] review: a finished torrent that seeds is renamed (paused while its files move, the run state noted), and a list
// without its file comes meanwhile: the end of the rename ran it again, unshared. It stays stopped and gives nothing
void TstBtCmdOrder::unsharedDuringARenameStaysStopped()
{
    const QString root = freshDir(QStringLiteral("cmdorder-renunshare"));
    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    const Made m = seededOne(a, root, 81);
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QTest::qWait(1000);
    QVERIFY(implOf(a)->runsForTests(m.id));
    qputenv("MX_TEST_RENAME_SLOW_MS", "3000");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_RENAME_SLOW_MS"); });
    const QString other = root + QStringLiteral("/other/other 81.bin");
    makeFile(other, 30000, 5);
    a.be->renameTorrentFiles(m.id, {{0, QStringLiteral("Sample Show 81/renamed 81.bin")}}, nullptr);
    a.plugin->setSharedFiles({sharedOne(other)});   // taken while the rename waits for its pause
    QVERIFY(listTaken());
    const QString renamed = m.save + QStringLiteral("/Sample Show 81/renamed 81.bin");
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo::exists(renamed); }, 20000));
    QString err;
    QCOMPARE(b.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/b-data"), false, {}, &err), m.id);
    bool ran = false;
    for (int i = 0; i < 70; ++i) {   // 7 s: the rename ends 3 s after its file moved
        if (i % 10 == 0) b.ctl->addPeer(m.id, a.endpoint());
        QTest::qWait(100);
        ran = ran || implOf(a)->runsForTests(m.id);
    }
    qInfo("unshared during its rename: ran after it %d, the other node got %lld bytes", int(ran), b.snap(m.id).totalDone);
    QVERIFY(!ran);
    QCOMPARE(b.snap(m.id).totalDone, qint64(0));
    QVERIFY(!a.snap(m.id).notSeeding.isEmpty());
    // shared again (under its new name): it seeds
    a.plugin->setSharedFiles({sharedOne(renamed)});
    QVERIFY2(QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 15000), "shared again: it does not seed");
    a.plugin->stop();
    b.plugin->stop();
}

// [btfix11-618] a finished torrent stopped because its file is unshared, and then the path of that file changes: the old path
// was no file of the torrent any more and that was taken for "shared again" (it served the unshared file). It stays stopped
// and gives nothing; the list with the file under its new path runs it. The "cut" ones are ended at the next start;
// "record of 6.17": without the note of which file each shared path is, moved while closed
void TstBtCmdOrder::unsharedAndItsPathChanges_data()
{
    QTest::addColumn<QString>("how");
    for (const char *h : {"rename", "move", "restart, then move", "cut rename", "cut move", "record of 6.17", "I2P and back", "added again"})
        QTest::newRow(h) << QString::fromLatin1(h);
}

void TstBtCmdOrder::unsharedAndItsPathChanges()
{
    QFETCH(QString, how);
    const quint32 seed = 90 + quint32(QByteArray(QTest::currentDataTag()).size());
    const QString root = freshDir(QStringLiteral("cmdorder-path-%1").arg(QString(how).remove(QLatin1Char(' ')).remove(QLatin1Char(',')).remove(QLatin1Char('.'))));
    auto a = std::make_unique<Node>(root + QStringLiteral("/a"));
    a->create();
    QVERIFY(a->start());
    // two files; the second one is never in the list (it neither stops the torrent nor keeps it stopped)
    const Made m = makeData(root + QStringLiteral("/data"), QStringLiteral("Sample Show %1").arg(seed),
                            {{QStringLiteral("Sample Show %1.bin").arg(seed), 5 * kPiece + 11}, {QStringLiteral("Second.bin"), kPiece + 5}}, false, seed);
    add(*a, m, false);
    QVERIFY(QTest::qWaitFor([&] { return a->snap(m.id).finished && a->snap(m.id).hasMetadata; }, 30000));
    int index = -1;
    const QList<mx::TorrentFile> all = a->snap(m.id).files;
    for (int i = 0; i < all.size(); ++i)
        if (all.at(i).path.endsWith(QStringLiteral("%1.bin").arg(seed))) index = i;
    QVERIFY(index >= 0);
    const QString file = m.save + QStringLiteral("/Sample Show %1/Sample Show %1.bin").arg(seed), second = QStringLiteral("Sample Show %1/Second.bin").arg(seed);
    const QString rel = QStringLiteral("Sample Show %1/Sample Show %1.bin").arg(seed), relNew = QStringLiteral("Sample Show %1/renamed.bin").arg(seed);
    const QString other = root + QStringLiteral("/other/other.bin"), moved = root + QStringLiteral("/moved");
    makeFile(other, 30000, 5);
    a->plugin->setSharedFiles({sharedOne(file)});
    QVERIFY(listTaken());
    QTest::qWait(1500);
    QVERIFY(implOf(*a)->runsForTests(m.id));
    a->plugin->setSharedFiles({sharedOne(other)});
    QVERIFY(QTest::qWaitFor([&] { return !implOf(*a)->runsForTests(m.id) && !a->snap(m.id).notSeeding.isEmpty(); }, 15000));
    QTest::qWait(1000);
    const bool cut = how.startsWith(QLatin1String("cut")), old = how == QLatin1String("record of 6.17");
    const bool renames = how.endsWith(QLatin1String("rename"));
    const bool i2p = how == QLatin1String("I2P and back"), again = how == QLatin1String("added again");   // (its path stays)
    const QString now = i2p || again ? file : renames ? m.save + QLatin1Char('/') + relNew : moved + QLatin1Char('/') + rel;
    if (cut || old || how.startsWith(QLatin1String("restart"))) {
        a->plugin->stop();
        a.reset();
        if (cut || old) {   // as a stop in the middle leaves it: the file is there already, the record says what was on its way
            QFile f(root + QStringLiteral("/a/bt/torrents/") + m.id + QStringLiteral(".json"));
            QVERIFY(f.open(QIODevice::ReadOnly));
            QVariantMap r = QJsonDocument::fromJson(f.readAll()).object().toVariantMap();
            f.close();
            QVERIFY(r.value(QStringLiteral("notShared")).toBool());
            QVERIFY(!r.value(QStringLiteral("sharedAt")).toMap().isEmpty());
            if (renames) {
                r.insert(QStringLiteral("namesTo"), QVariantMap{{QString::number(index), relNew}});
            } else {
                r.insert(QStringLiteral("movingTo"), moved);
                r.insert(QStringLiteral("movingSince"), QDateTime::currentMSecsSinceEpoch());
                r.insert(QStringLiteral("movingFromRoot"), mx::storageRootOf(m.save + QStringLiteral("/.")));
                r.insert(QStringLiteral("movingOwn"), QVariantMap{{QString::number(index), mx::fileIdentityOf(file).toVariant()},
                                                                   {QString::number(1 - index), mx::fileIdentityOf(m.save + QLatin1Char('/') + second).toVariant()}});
            }
            if (old)
                r.remove(QStringLiteral("sharedAt"));
            QVERIFY(QDir().mkpath(QFileInfo(now).absolutePath()));
            QVERIFY(QFile::rename(file, now));
            if (!renames) QVERIFY(QFile::rename(m.save + QLatin1Char('/') + second, moved + QLatin1Char('/') + second));
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(f.write(QJsonDocument(QJsonObject::fromVariantMap(r)).toJson()) > 0);
        }
        a = std::make_unique<Node>(root + QStringLiteral("/a"));
        a->create();
        QVERIFY(a->start());
        a->plugin->setSharedFiles({sharedOne(other)});
        QVERIFY(listTaken());
        QTest::qWait(2000);
    }
    if (how.endsWith(QLatin1String("rename")) && !cut)
        a->be->renameTorrentFiles(m.id, {{index, relNew}}, nullptr);
    else if (how.endsWith(QLatin1String("move")) && !cut)
        a->be->moveStorage(m.id, moved);
    if (i2p) {   // to the session of the torrents only over I2P and back: a new record each time
        implOf(*a)->setI2pSwitchDelay(0, 0);
        QVERIFY(a->be->setTorrentI2pMode(m.id, mx::I2pMode::Only));
        QTest::qWait(4000);
        qInfo() << "only over I2P: paused" << a->snap(m.id).paused << a->snap(m.id).notShared << a->snap(m.id).notSeeding;
        QCOMPARE(a->be->torrentI2pMode(m.id), mx::I2pMode::Only);
        QVERIFY(a->snap(m.id).paused);
        QVERIFY(a->snap(m.id).notShared);
        QVERIFY(a->be->setTorrentI2pMode(m.id, mx::I2pMode::Off));
        QTest::qWait(3000);
        QCOMPARE(a->be->torrentI2pMode(m.id), mx::I2pMode::Off);
    } else if (again) {   // the user opens the same .torrent again: the torrent that is there stays as it is
        QString e;
        QCOMPARE(a->be->addTorrent(QString(), m.torrent, m.save, false, {}, &e), m.id);
        QTest::qWait(1500);
    } else {
        QVERIFY2(QTest::qWaitFor([&] { return QFileInfo::exists(now) && !QFileInfo::exists(file); }, 20000), "its file is not at its new path");
    }
    QTest::qWait(1000);
    a->plugin->setSharedFiles({});   // the next list (without it too)
    QVERIFY(listTaken());
    Node b(root + QStringLiteral("/b"));
    b.create();
    QVERIFY(b.start());
    QString err;
    QCOMPARE(b.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/b-data"), false, {}, &err), m.id);
    for (int i = 0; i < 8; ++i) {
        b.ctl->addPeer(m.id, a->endpoint());
        QTest::qWait(1000);
    }
    qInfo("unshared, then %s: runs %d, the other node got %lld bytes", qPrintable(how), int(implOf(*a)->runsForTests(m.id)), b.snap(m.id).totalDone);
    QCOMPARE(b.snap(m.id).totalDone, qint64(0));
    QVERIFY(!implOf(*a)->runsForTests(m.id));
    if (renames || (!cut && !old))   // (moved while closed: checked in full there first, once it may run; not finished until then)
        QVERIFY(!a->snap(m.id).notSeeding.isEmpty());
    // shared again under its new path: served
    // (which file it was is not known in a record of 6.17: every file of it must be in the list then)
    if (old) {
        a->plugin->setSharedFiles({sharedOne(now)});
        QTest::qWait(4000);
        QVERIFY(!implOf(*a)->runsForTests(m.id));
        a->plugin->setSharedFiles({sharedOne(now), sharedOne(moved + QLatin1Char('/') + second)});
    } else {
        a->plugin->setSharedFiles({sharedOne(now)});
    }
    QVERIFY2(QTest::qWaitFor([&] { return implOf(*a)->runsForTests(m.id); }, 15000), "shared again: it does not seed");
    // (a node that did not dial it before: b's dials that failed while it was not shared make libtorrent wait a minute or
    // more before its next one)
    b.plugin->stop();
    Node c(root + QStringLiteral("/c"));
    c.create();
    QVERIFY(c.start());
    QCOMPARE(c.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/c-data"), false, {}, &err), m.id);
    QVERIFY2(QTest::qWaitFor([&] {
                 c.ctl->addPeer(m.id, a->endpoint());
                 return c.snap(m.id).finished;
             }, 30000), "shared again: not served");
    a->plugin->stop();
    c.plugin->stop();
}

// [btfix11-618] a finished torrent whose file is unshared, run by its row (a start, a repair): the next look at the list stops
// it again
void TstBtCmdOrder::unsharedFoundRunningIsStopped()
{
    const QString root = freshDir(QStringLiteral("cmdorder-foundrunning"));
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    const Made m = seededOne(a, root, 82);
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QTest::qWait(1000);
    const QString other = root + QStringLiteral("/other/other 82.bin");
    makeFile(other, 30000, 5);
    a.plugin->setSharedFiles({sharedOne(other)});
    QVERIFY(QTest::qWaitFor([&] { return !implOf(a)->runsForTests(m.id) && !a.snap(m.id).notSeeding.isEmpty(); }, 15000));
    a.be->resumeTorrent(m.id);
    QTest::qWait(3000);
    qInfo("run by its row although unshared: runs %d", int(implOf(a)->runsForTests(m.id)));
    QVERIFY(!implOf(a)->runsForTests(m.id));
    QVERIFY(!a.snap(m.id).notSeeding.isEmpty());
    a.plugin->stop();
}

// [btfix11-618] a shared torrent is renamed: a list that still has its old name does not stop it. A list with neither name comes
// next (unshared before any list had the new one): it stops; it was dropped from the notes with its old name and seeded on.
// Another file under the old name is not "shared again"; the new name is
void TstBtCmdOrder::renamedThenUnshared_data()
{
    QTest::addColumn<bool>("moves");
    QTest::newRow("rename") << false;
    QTest::newRow("move") << true;   // Change Destination
}

void TstBtCmdOrder::renamedThenUnshared()
{
    QFETCH(bool, moves);
    const QString root = freshDir(QStringLiteral("cmdorder-renamedunshared-%1").arg(int(moves)));
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    const Made m = seededOne(a, root, 86);
    const QString old = m.files.first(), now = moves ? root + QStringLiteral("/moved") + old.mid(m.save.size()) : m.save + QStringLiteral("/Sample Show 86/renamed 86.bin"), other = root + QStringLiteral("/other/other 86.bin");
    makeFile(other, 30000, 5);
    const mx::SharedFile before = sharedOne(old);
    a.plugin->setSharedFiles({before});
    QVERIFY(listTaken());
    QTest::qWait(1500);
    QVERIFY(implOf(a)->runsForTests(m.id));
    if (moves)
        a.be->moveStorage(m.id, root + QStringLiteral("/moved"));
    else
        a.be->renameTorrentFiles(m.id, {{0, QStringLiteral("Sample Show 86/renamed 86.bin")}}, nullptr);
    QVERIFY(QTest::qWaitFor([&] { return QFileInfo::exists(now) && implOf(a)->runsForTests(m.id); }, 20000));
    a.plugin->setSharedFiles({before, sharedOne(other)});
    QVERIFY(listTaken());
    QTest::qWait(2500);
    const bool stale = implOf(a)->runsForTests(m.id);
    a.plugin->setSharedFiles({sharedOne(other)});
    const bool stopped = QTest::qWaitFor([&] { return !implOf(a)->runsForTests(m.id); }, 10000);
    QTest::qWait(1500);
    makeFile(old, 30000, 6);
    a.plugin->setSharedFiles({sharedOne(old), sharedOne(other)});
    QVERIFY(listTaken());
    QTest::qWait(2500);
    const bool wrong = implOf(a)->runsForTests(m.id);
    a.plugin->setSharedFiles({sharedOne(now)});
    const bool again = QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 10000);
    qInfo("renamed or moved: runs with the old name listed %d, unshared: stopped %d, another file under the old name: runs %d, shared again: runs %d",
          int(stale), int(stopped), int(wrong), int(again));
    QVERIFY(stale);
    QVERIFY(stopped);
    QVERIFY(!wrong);
    QVERIFY(again);
    a.plugin->stop();
}

// [btfix11-618] a torrent that is not in the session yet (its add on its way; the wait of the switch to I2P): what is asked then
// is done in its order, and the last one stands: a pause after a resume was dropped, and it ran while its row said paused
void TstBtCmdOrder::lastWordBeforeItsAdd_data()
{
    QTest::addColumn<bool>("i2p");
    QTest::addColumn<QString>("asked");
    QTest::newRow("add, resume pause") << false << QStringLiteral("rp");
    QTest::newRow("add, pause resume pause") << false << QStringLiteral("prp");
    QTest::newRow("add, pause resume") << false << QStringLiteral("pr");
    QTest::newRow("I2P, resume pause") << true << QStringLiteral("rp");
    QTest::newRow("I2P, pause resume pause") << true << QStringLiteral("prp");
}

void TstBtCmdOrder::lastWordBeforeItsAdd()
{
    QFETCH(bool, i2p);
    QFETCH(QString, asked);
    const QString root = freshDir(QStringLiteral("cmdorder-lastword-%1-%2").arg(int(i2p)).arg(asked));
    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    const Made m = seededOne(b, root, 87);
    const auto ask = [&] {
        for (const QChar c : asked) {
            if (c == QLatin1Char('p')) a.be->pauseTorrent(m.id);
            else a.be->resumeTorrent(m.id);
        }
    };
    QString err;
    const bool stays = asked.endsWith(QLatin1Char('p'));
    QCOMPARE(a.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/a-data"), false, {}, &err), m.id);
    if (i2p) {
        QTest::qWait(2000);
        implOf(a)->setI2pSwitchDelay(2500, 2500);
        QVERIFY(a.be->setTorrentI2pMode(m.id, mx::I2pMode::Only));
    }
    ask();
    for (int i = 0; i < 6; ++i) {
        QTest::qWait(1000);
        a.ctl->addPeer(m.id, b.endpoint());
    }
    const bool runs = implOf(a)->runsForTests(m.id);
    qInfo("asked before it was in the session (%s): runs %d, paused %d, got %lld bytes", qPrintable(asked), int(runs), int(a.snap(m.id).paused),
          a.snap(m.id).totalDone);
    QCOMPARE(a.snap(m.id).paused, stays);
    if (!i2p) {
        QCOMPARE(runs, !stays);
        if (stays) QCOMPARE(a.snap(m.id).totalDone, qint64(0));
        else QVERIFY(QTest::qWaitFor([&] { return a.snap(m.id).finished; }, 30000));
    }
    a.plugin->stop();
    b.plugin->stop();
}

// [btfix11-618] stopped by the seed limit, then paused by the engine (its check after an unclean stop does that, and does not
// resume one that is not seeding): a higher limit runs it again; it stayed stopped, and Resume did not help
void TstBtCmdOrder::seedLimitRaisedAfterAPause()
{
    const QString root = freshDir(QStringLiteral("cmdorder-limitpause"));
    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
    a.create();   // (it switches the limit off)
    a.settings.setValue(QString(mx::keys::bt::SeedRatioLimit), 0.5);
    a.settings.setValue(QString(mx::keys::bt::SeedLimitAction), QStringLiteral("pause"));
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    const Made m = seededOne(a, root, 88);
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QString err;
    QCOMPARE(b.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/b-data"), false, {}, &err), m.id);
    b.ctl->addPeer(m.id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.snap(m.id).finished; }, 60000));
    QVERIFY2(QTest::qWaitFor([&] { return a.snap(m.id).paused && !implOf(a)->runsForTests(m.id); }, 30000), "the limit did not stop it");
    a.be->pauseTorrent(m.id);
    QTest::qWait(1000);
    a.settings.setValue(QString(mx::keys::bt::SeedRatioLimit), 50.0);
    const bool again = QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 10000);
    qInfo("the limit raised after a pause: runs %d, %s", int(again), qPrintable(a.snap(m.id).notSeeding));
    QVERIFY(again);
    a.plugin->stop();
    b.plugin->stop();
}

// [btfix11-618] finished torrents over "Active seeds", queued when the program closes: after a restart, and after a second
// one, the allowed number seeds and the others are queued, none is paused; one the user pauses gives its slot to a queued one
// and stays paused itself. (libtorrent counts an idle seed for its first minute only: looked at well before that)
void TstBtCmdOrder::queuedAtTheCloseQueuedAgain()
{
    const QString root = freshDir(QStringLiteral("cmdorder-queued"));
    QList<Made> all;
    for (int run = 0; run < 3; ++run) {
        Node a(root + QStringLiteral("/a"));
        a.create();
        a.settings.setValue(QString(mx::keys::bt::MaxActiveSeeds), 1);
        QVERIFY(a.start());
        if (run == 0)
            for (quint32 i = 0; i < 4; ++i) all << seededOne(a, root, 90 + i);
        const auto count = [&](const std::function<bool(const QString &)> &f) {
            return int(std::count_if(all.cbegin(), all.cend(), [&](const Made &m) { return f(m.id); }));
        };
        const auto runs = [&](const QString &id) { return implOf(a)->runsForTests(id); };
        const auto queued = [&](const QString &id) { return !runs(id) && !a.snap(id).paused && a.snap(id).statusText.contains(QLatin1String("queued")); };
        const auto paused = [&](const QString &id) { return a.snap(id).paused; };
        QElapsedTimer t;
        t.start();
        const bool ok = QTest::qWaitFor([&] { return count(runs) == 1 && count(queued) == 3; }, 40000);
        qInfo("start %d: after %lld ms %d seed, %d queued, %d paused", run, t.elapsed(), count(runs), count(queued), count(paused));
        QVERIFY(ok);
        QCOMPARE(count(paused), 0);
        if (run == 2) {
            const auto it = std::find_if(all.cbegin(), all.cend(), [&](const Made &m) { return runs(m.id); });
            QVERIFY(it != all.cend());
            a.be->pauseTorrent(it->id);
            QVERIFY(QTest::qWaitFor([&] { return !runs(it->id) && paused(it->id); }, 10000));
            const bool next = QTest::qWaitFor([&] { return count(runs) >= 1; }, 60000);
            qInfo("the running one paused: after it %d seed, %d paused", count(runs), count(paused));
            QVERIFY(next);
            QVERIFY(paused(it->id) && !runs(it->id));
            QCOMPARE(count(paused), 1);
        }
        a.plugin->stop();
        a.destroy();
    }
}

namespace {
struct Seeds {   // four finished torrents with "Active seeds" 1, on one profile
    QString root;
    QList<Made> all;
    void setUp(Node &a) const
    {
        a.create();
        a.settings.setValue(QString(mx::keys::bt::MaxActiveSeeds), 1);
    }
    int runs(Node &a) const
    {
        return int(std::count_if(all.cbegin(), all.cend(), [&](const Made &m) { return implOf(a)->runsForTests(m.id); }));
    }
    static bool isQueued(Node &a, const QString &id)
    {
        return !implOf(a)->runsForTests(id) && !a.snap(id).paused && a.snap(id).statusText.contains(QLatin1String("queued"));
    }
    int queued(Node &a) const
    {
        return int(std::count_if(all.cbegin(), all.cend(), [&](const Made &m) { return isQueued(a, m.id); }));
    }
    int paused(Node &a) const
    {
        return int(std::count_if(all.cbegin(), all.cend(), [&](const Made &m) { return a.snap(m.id).paused; }));
    }
};

bool copyProfile(const QString &from, const QString &to)
{
    if (!QDir().mkpath(to)) return false;
    bool ok = true;
    for (const QFileInfo &i : QDir(from).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot))
    {
        const QString dest = to + QLatin1Char('/') + i.fileName();
        if (i.isDir()) {
            ok = copyProfile(i.filePath(), dest) && ok;
            continue;
        }
        // (a file still being written beside its name, "<id>.fastresume.AbCdEf": its writer has it open or renames it right
        // now, and a start reads none of them: one that cannot be copied is not missing from the copy)
        static const QRegularExpression unfinished(QStringLiteral("\\.(fastresume|json)\\.[A-Za-z]{6}$"));
        if (QFile::copy(i.filePath(), dest) || unfinished.match(i.fileName()).hasMatch())
            continue;
        ok = !QFileInfo::exists(i.filePath()) && ok;   // (asked now: `i` answers from the listing)
        if (!ok)
            qWarning("not copied: %s", qPrintable(i.filePath()));
    }
    return ok;
}
} // namespace

// [btfix11-618] killed soon after a start (its profile copied then): the first resume data of a queued torrent is
// written while its check at the start still holds it upload only. The next start has them queued, not paused, and the one
// that ran is under "Active seeds" still
void TstBtCmdOrder::killedEarlyQueuedAgain_data()
{
    QTest::addColumn<int>("syncMs");
    QTest::newRow("a fast disk") << 0;
    QTest::newRow("a slow disk") << 400;
}

void TstBtCmdOrder::killedEarlyQueuedAgain()
{
    QFETCH(int, syncMs);
    const QList<int> kAt = {0, 10, 25, 50, 100, 200, 400, 800, 2000};   // ms after the start
    Seeds s{freshDir(QStringLiteral("cmdorder-early%1").arg(syncMs)), {}};
    {
        Node a(s.root + QStringLiteral("/a"));
        s.setUp(a);
        QVERIFY(a.start());
        for (quint32 i = 0; i < 4; ++i) s.all << seededOne(a, s.root, 94 + i);
        QVERIFY(QTest::qWaitFor([&] { return s.runs(a) == 1 && s.queued(a) == 3; }, 40000));
        a.plugin->stop();
        a.destroy();
    }
    {
        Node a(s.root + QStringLiteral("/a"));
        s.setUp(a);
        QVERIFY(a.start());
        syncwaits::extraDelayMs() = syncMs;   // (the answers to its first saves are written after the hold has ended)
        QElapsedTimer t;
        t.start();
        for (const int ms : kAt) {
            QTest::qWait(int(qMax<qint64>(0, ms - t.elapsed())));
            QVERIFY(copyProfile(s.root + QStringLiteral("/a"), s.root + QStringLiteral("/killed%1").arg(ms)));
        }
        syncwaits::extraDelayMs() = 0;
        a.plugin->stop();
        a.destroy();
    }
    int bad = 0;
    for (const int ms : kAt) {
        Node a(s.root + QStringLiteral("/killed%1").arg(ms));
        s.setUp(a);
        QVERIFY(a.start(60000));
        const bool ok = QTest::qWaitFor([&] { return s.runs(a) == 1 && s.queued(a) == 3; }, 20000);
        qInfo("killed %d ms after its start: %d seed, %d queued, %d paused", ms, s.runs(a), s.queued(a), s.paused(a));
        bad += !ok || s.paused(a) != 0;
        a.plugin->stop();
        a.destroy();
    }
    QCOMPARE(bad, 0);
}

void TstBtCmdOrder::queuedWithADamagedFile_data()
{
    QTest::addColumn<bool>("deleted");
    QTest::newRow("deleted") << true;
    QTest::newRow("changed at the same size") << false;
}

// [btfix11-618] a file of a queued finished torrent is deleted or changed while the program does not run: its row says so
// after the start (libtorrent checks a paused torrent only when it runs or the queue may run it). The others stay queued
void TstBtCmdOrder::queuedWithADamagedFile()
{
    QFETCH(bool, deleted);
    Seeds s{freshDir(QStringLiteral("cmdorder-damaged%1").arg(int(deleted))), {}};
    QString id, file;
    {
        Node a(s.root + QStringLiteral("/a")), b(s.root + QStringLiteral("/b"));
        s.setUp(a);
        b.create();
        QVERIFY(a.start());
        QVERIFY(b.start());
        for (quint32 i = 0; i < 4; ++i) {   // downloaded: what changes in files it did not write itself is not noticed
            s.all << seededOne(b, s.root, 98 + i);
            QString err;
            QCOMPARE(a.be->addTorrent(QString(), s.all.last().torrent, s.root + QStringLiteral("/a-data"), false, {}, &err), s.all.last().id);
            a.ctl->addPeer(s.all.last().id, b.endpoint());
            QVERIFY(QTest::qWaitFor([&] { return a.snap(s.all.last().id).finished; }, 60000));
        }
        b.plugin->stop();
        QVERIFY(QTest::qWaitFor([&] { return s.queued(a) >= 1; }, 60000));
        QTest::qWait(8000);   // (its files are noted when they stand still)
        for (const Made &m : std::as_const(s.all))
            if (Seeds::isQueued(a, m.id)) {
                id = m.id;
                file = s.root + QStringLiteral("/a-data") + m.files.first().mid(m.save.size());
            }
        QVERIFY(!id.isEmpty());
        a.plugin->stop();
        a.destroy();
    }
    if (deleted) {
        QVERIFY(QFile::remove(file));
    } else {
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.write(QByteArray(int(2 * kPiece), 'U')) > 0);
    }
    Node a(s.root + QStringLiteral("/a"));
    s.setUp(a);
    QVERIFY(a.start(60000));
    const auto said = [&] { return a.snap(id).filesMissing || a.snap(id).filesChangedKept; };
    QElapsedTimer t;
    t.start();
    const bool ok = QTest::qWaitFor([&] { return said() && a.snap(id).filesMissing; }, 60000);
    const mx::TorrentSnapshot x = a.snap(id);
    int others = 0;
    for (const Made &m : std::as_const(s.all)) others += m.id != id && (a.snap(m.id).paused || a.snap(m.id).filesMissing);
    qInfo("after %lld ms: '%s', paused %d, files missing %d, kept as changed %d, done %lld of %lld; of the others %d paused or not whole, %d queued", t.elapsed(),
          qPrintable(x.statusText), int(x.paused), int(x.filesMissing), int(x.filesChangedKept), x.totalDone, x.totalSize, others, s.queued(a));
    QVERIFY(ok);
    QVERIFY(!x.paused);
    QCOMPARE(x.filesChangedKept, !deleted);
    QCOMPARE(others, 0);
    QVERIFY(s.queued(a) >= 2);
    a.plugin->stop();
}

void TstBtCmdOrder::checkOfAQueuedOne_data()
{
    QTest::addColumn<QString>("which");
    QTest::newRow("queued") << QStringLiteral("queued");
    QTest::newRow("running") << QStringLiteral("running");
    QTest::newRow("seeding paused by the user") << QStringLiteral("paused");
}

// [btfix11-618] Verify File on a finished torrent that waits in the queue: checked, and it waits in the queue again; one the
// user paused is paused again
void TstBtCmdOrder::checkOfAQueuedOne()
{
    QFETCH(QString, which);
    Seeds s{freshDir(QStringLiteral("cmdorder-checkqueued-") + which), {}};
    Node a(s.root + QStringLiteral("/a"));
    s.setUp(a);
    QVERIFY(a.start(60000));
    for (quint32 i = 0; i < 4; ++i) s.all << seededOne(a, s.root, 102 + i);
    QVERIFY(QTest::qWaitFor([&] { return s.runs(a) == 1 && s.queued(a) == 3; }, 40000));
    QString id;
    for (const Made &m : std::as_const(s.all))
        if ((which == QLatin1String("running")) != Seeds::isQueued(a, m.id)) id = m.id;
    QVERIFY(!id.isEmpty());
    const bool paused = which == QLatin1String("paused");
    if (paused) {
        a.be->setSeedingPaused(id, true);
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).seedPaused; }, 10000));
    }
    const int checks = a.snap(id).checksDone;
    a.be->recheck(id, mx::TorrentBackend::RecheckNothingFetched);
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).checksDone > checks; }, 30000));
    QTest::qWait(3000);
    const bool ok = QTest::qWaitFor([&] { return s.runs(a) == 1 && s.queued(a) == (paused ? 2 : 3); }, 40000);
    qInfo("checked: %d seed, %d queued, %d paused; it: '%s', paused %d", s.runs(a), s.queued(a), s.paused(a), qPrintable(a.snap(id).statusText),
          int(a.snap(id).paused));
    QVERIFY(ok);
    QCOMPARE(s.paused(a), paused ? 1 : 0);
    QCOMPARE(a.snap(id).seedPaused, paused);
    a.plugin->stop();
}

// [btfix11-618] what the engine asks before a torrent that went on without its row may write into a file on the disk: a file
// libtorrent made is its own; the same file written over in place (its number and birth time stay) is the user's
void TstBtCmdOrder::writtenOverIsForeign()
{
    const QString root = freshDir(QStringLiteral("cmdorder-foreign"));
    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    const Made m = seededOne(b, root, 89);
    QString err;
    const QString file = root + QStringLiteral("/a-data") + m.files.first().mid(m.save.size());
    QCOMPARE(a.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/a-data"), false, {}, &err), m.id);
    a.ctl->addPeer(m.id, b.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return a.snap(m.id).finished; }, 60000));
    QTest::qWait(8000);   // (noted when it stands still)
    const auto foreign = [&] {
        auto got = std::make_shared<QList<int>>(QList<int>{-1});   // -1: no answer
        a.be->askForeignFiles(m.id, {0}, &a.settings, [got](const QList<int> &x) { *got = x; });
        (void)QTest::qWaitFor([&] { return got->value(0, 0) != -1; }, 10000);
        return *got;
    };
    const QList<int> own = foreign();
    {
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.write("the user's text") > 0);
    }
    QTest::qWait(1500);
    const QList<int> after = foreign();
    qInfo() << "foreign: before" << own << "written over in place" << after;
    QVERIFY(own.isEmpty());
    QCOMPARE(after, QList<int>{0});
    a.plugin->stop();
    b.plugin->stop();
}

// [btfix11-618] stopped at its end because seeding was off, then a restart, then seeding switched on: it stays stopped (6.17 has
// nothing that runs it then either); its file unshared and shared again runs it, as in 6.17
void TstBtCmdOrder::seedingOffAtItsEndAsBefore()
{
    const QString root = freshDir(QStringLiteral("cmdorder-seedoff"));
    Made m;
    {
        Node a(root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedCompleted), false);
        a.create();
        QVERIFY(a.start());
        m = seededOne(a, root, 84);
        QVERIFY(QTest::qWaitFor([&] { return !implOf(a)->runsForTests(m.id); }, 20000));
        QTest::qWait(1500);
        a.destroy();
    }
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedCompleted), false);
    a.create();
    QVERIFY(a.start());
    QTest::qWait(1500);
    a.settings.setValue(QString(mx::keys::bt::SeedCompleted), true);
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QTest::qWait(3000);
    const bool ran = implOf(a)->runsForTests(m.id);
    const QString other = root + QStringLiteral("/other/other 84.bin");
    makeFile(other, 30000, 5);
    a.plugin->setSharedFiles({sharedOne(other)});
    QVERIFY(listTaken());
    QTest::qWait(2500);
    QVERIFY(!implOf(a)->runsForTests(m.id));
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    const bool again = QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 10000);
    qInfo("seeding off at its end, a restart, seeding on: runs %d; shared again: runs %d", int(ran), int(again));
    QVERIFY(!ran);
    QVERIFY(again);
    a.plugin->stop();
}

namespace {
QStringList g_notRun;
QtMessageHandler g_prevNotRun = nullptr;
QMutex g_notRunMutex;
void keepNotRun(QtMsgType type, const QMessageLogContext &c, const QString &msg)
{
    if (msg.contains(QLatin1String("not run:"))) {
        QMutexLocker l(&g_notRunMutex);
        g_notRun << msg;
    }
    if (g_prevNotRun) g_prevNotRun(type, c, msg);
}
} // namespace

// [btfix11-618] the one gate: a stopped torrent, and every note that says "run it later" left behind and cashed three times:
// nothing runs, and the log says once why. After the act that takes the stop back it runs
void TstBtCmdOrder::notesRunNothingStopped_data()
{
    QTest::addColumn<QString>("stop");
    QTest::addColumn<QString>("why");
    QTest::newRow("paused") << QStringLiteral("pause") << QStringLiteral("it is paused");
    QTest::newRow("paused, after a restart") << QStringLiteral("restart") << QStringLiteral("it is paused");
    QTest::newRow("seeding paused") << QStringLiteral("seeding") << QStringLiteral("its seeding is paused");
    QTest::newRow("unshared") << QStringLiteral("unshared") << QStringLiteral("a file of it is not shared");
    QTest::newRow("seed limit") << QStringLiteral("limit") << QStringLiteral("its seed limit was reached");
    QTest::newRow("seeding off at its end") << QStringLiteral("off") << QStringLiteral("seeding was off when it finished");
}
void TstBtCmdOrder::notesRunNothingStopped()
{
    QFETCH(QString, stop);
    QFETCH(QString, why);
    const QString root = freshDir(QStringLiteral("cmdorder-notes-") + stop);
    auto a = std::make_unique<Node>(root + QStringLiteral("/a"));
    if (stop == QLatin1String("off")) a->settings.setValue(QString(mx::keys::bt::SeedCompleted), false);
    if (stop == QLatin1String("limit")) a->settings.setValue(QString(mx::keys::bt::SeedTimeLimitMin), 0);
    a->create();
    QVERIFY(a->start());
    const Made m = seededOne(*a, root, 83);
    const auto runs = [&] { return implOf(*a)->runsForTests(m.id); };
    if (stop == QLatin1String("pause") || stop == QLatin1String("restart")) {
        a->be->pauseTorrent(m.id);
    } else if (stop == QLatin1String("seeding")) {
        a->be->setSeedingPaused(m.id, true);
    } else if (stop == QLatin1String("unshared")) {
        a->plugin->setSharedFiles({sharedOne(m.files.first())});
        QVERIFY(listTaken());
        QTest::qWait(1000);
        const QString other = root + QStringLiteral("/other/other 83.bin");
        makeFile(other, 30000, 5);
        a->plugin->setSharedFiles({sharedOne(other)});
    } else if (stop == QLatin1String("limit")) {
        Node b(root + QStringLiteral("/b"));
        b.create();
        QVERIFY(b.start());
        QString err;
        QCOMPARE(b.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/b-data"), false, {}, &err), m.id);
        b.ctl->addPeer(m.id, a->endpoint());
        QVERIFY(QTest::qWaitFor([&] { return b.snap(m.id).finished; }, 30000));
        a->settings.setValue(QString(mx::keys::bt::SeedRatioLimit), 0.1);
    }
    QVERIFY2(QTest::qWaitFor([&] { return !runs(); }, 20000), "not stopped");
    QTest::qWait(1500);
    if (stop == QLatin1String("restart")) {
        a->destroy();
        a = std::make_unique<Node>(root + QStringLiteral("/a"));
        a->create();
        QVERIFY(a->start());
        QVERIFY(QTest::qWaitFor([&] { return a->snap(m.id).finished; }, 20000));
        QTest::qWait(500);
        QVERIFY(!runs());
    }
    {
        QMutexLocker l(&g_notRunMutex);
        g_notRun.clear();
    }
    g_prevNotRun = qInstallMessageHandler(keepNotRun);
    const auto back = qScopeGuard([] { qInstallMessageHandler(g_prevNotRun); });
    implOf(*a)->leaveNotesForTests(m.id);
    bool ran = false;
    for (int i = 0; i < 20; ++i) {
        ran = ran || runs();
        QTest::qWait(100);
    }
    QStringList said;
    {
        QMutexLocker l(&g_notRunMutex);
        said = g_notRun;
    }
    QVERIFY2(!ran, "a note ran it");
    QCOMPARE(said.size(), 1);
    QVERIFY2(said.first().contains(why), qPrintable(said.first()));
    // the act that takes the stop back
    if (stop == QLatin1String("pause") || stop == QLatin1String("restart")) a->be->resumeTorrent(m.id);
    else if (stop == QLatin1String("unshared")) a->plugin->setSharedFiles({sharedOne(m.files.first())});
    else if (stop == QLatin1String("limit")) {
        a->settings.setValue(QString(mx::keys::bt::SeedRatioLimit), 0.0);
    } else if (stop == QLatin1String("off")) {
        a->settings.setValue(QString(mx::keys::bt::SeedCompleted), true);
        QTest::qWait(500);
        a->be->setSeedingPaused(m.id, false);
    } else a->be->setSeedingPaused(m.id, false);
    QVERIFY2(QTest::qWaitFor([&] { return runs(); }, 15000), "it does not run after its stop was taken back");
    a->plugin->stop();
}

// [btfix11-618] review: held for the shared list, the user pauses its seeding, the list settles (its file is still shared):
// the end of the hold ran it. It stays paused until the user resumes it
void TstBtCmdOrder::pausedSeedingDuringAListHold()
{
#ifdef Q_OS_WIN
    QSKIP("a folder link is made with the shell on Windows");
#else
    const QString root = freshDir(QStringLiteral("cmdorder-pausehold"));
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    const Made m = seededOne(a, root, 84);
    QVERIFY(QFile::link(QFileInfo(m.files.first()).absolutePath(), root + QStringLiteral("/linked")));
    const QString spelled = root + QStringLiteral("/linked/") + QFileInfo(m.files.first()).fileName();
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QTest::qWait(500);
    mx::bt::BtPlugin::setSlowPathsForTests(3000000);
    a.plugin->setSharedFiles({sharedOne(spelled)});
    QVERIFY(QTest::qWaitFor([&] { return !implOf(a)->runsForTests(m.id); }, 2000));
    a.be->setSeedingPaused(m.id, true);
    QTest::qWait(300);
    QVERIFY2(mx::btListsWaitingForTests() > 0, "the window was not tested: the list was taken already");
    mx::bt::BtPlugin::setSlowPathsForTests(0);
    QVERIFY(listTaken());
    const bool ran = QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 4000);
    qInfo("its seeding paused while it was held, the hold over: ran %d", int(ran));
    QVERIFY(!ran);
    QVERIFY(a.snap(m.id).seedPaused);
    a.be->setSeedingPaused(m.id, false);
    QVERIFY(QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 10000));
    a.plugin->stop();
#endif
}

// [btfix11-618] review: paused by the user, Verify File (it runs for the check only), and a hold for the shared list that
// comes and goes during the check: the check goes on after the hold and ends, and the torrent is paused as before
void TstBtCmdOrder::checkOfAPausedOneOverAListHold()
{
#ifdef Q_OS_WIN
    QSKIP("a folder link is made with the shell on Windows");
#else
    const QString root = freshDir(QStringLiteral("cmdorder-checkhold"));
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    const Made m = makeData(root + QStringLiteral("/data"), QStringLiteral("Sample Show 85"),
                            {{QStringLiteral("Sample Show 85.bin"), 384 * 1024 * 1024 + 11}}, false, 85);
    add(a, m, false);
    QVERIFY(QTest::qWaitFor([&] { return a.snap(m.id).finished; }, 120000));
    QVERIFY(QFile::link(QFileInfo(m.files.first()).absolutePath(), root + QStringLiteral("/linked")));
    const QString spelled = root + QStringLiteral("/linked/") + QFileInfo(m.files.first()).fileName();
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QTest::qWait(500);
    a.be->pauseTorrent(m.id);
    QVERIFY(QTest::qWaitFor([&] { return !implOf(a)->runsForTests(m.id) && a.snap(m.id).paused; }, 10000));
    const int checks = a.snap(m.id).checksDone;
    mx::bt::BtPlugin::setSlowPathsForTests(3000000);
    a.be->recheck(m.id, mx::TorrentBackend::RecheckNothingFetched | mx::TorrentBackend::RecheckMayRepair);
    a.plugin->setSharedFiles({sharedOne(spelled)});
    QTest::qWait(1000);
    const bool held = !implOf(a)->runsForTests(m.id) && a.snap(m.id).checksDone == checks;
    qInfo("held during the check %d", int(held));
    if (!held && a.snap(m.id).checksDone > checks) QSKIP("the check was over before the hold came");
    QVERIFY(held);
    mx::bt::BtPlugin::setSlowPathsForTests(0);
    QVERIFY(listTaken());
    QVERIFY2(QTest::qWaitFor([&] { return a.snap(m.id).checksDone > checks; }, 120000), "the check does not go on after the hold");
    const bool ran = QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 4000);
    qInfo("the check ended after the hold: runs %d", int(ran));
    QVERIFY(!ran);
    QVERIFY(a.snap(m.id).paused);
    a.plugin->stop();
#endif
}

// [btfix11-618] a finished torrent paused while its folder is away: when the folder is back its files are found whole and its
// upload-only hold ends; that end made it auto-managed, and libtorrent ran it (the same end after the shared list stopped
// it served an unshared file, the "proof running" row on Windows). It stays paused; a resume runs it
void TstBtCmdOrder::pausedWhileItsFolderIsAwayStaysPaused()
{
    const QString root = freshDir(QStringLiteral("cmdorder-pausedaway"));
    Made m;
    {
        Node a(root + QStringLiteral("/a"));
        a.create();
        QVERIFY(a.start());
        m = seededOne(a, root, 79);
        QTest::qWait(1500);
        a.destroy();
    }
    const QString away = root + QStringLiteral("/data-away");
    QVERIFY(QDir().rename(m.save, away));
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QVERIFY2(QTest::qWaitFor([&] { return !a.snap(m.id).folderWaiting.isEmpty(); }, 15000), "not held for its folder");
    a.be->pauseTorrent(m.id);
    QTest::qWait(500);
    QVERIFY(QDir().rename(away, m.save));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(m.id).folderWaiting.isEmpty() && a.snap(m.id).finished; }, 30000));
    const bool ran = QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 5000);
    qInfo("paused while its folder was away, the folder back: runs %d, snapshot paused %d", int(ran), int(a.snap(m.id).paused));
    QVERIFY2(!ran, "it runs although it was paused");
    a.be->resumeTorrent(m.id);
    QVERIFY(QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 10000));
    a.plugin->stop();
}

// [btfix11-618] a torrent held for the shared list (its file's share changed to a spelling through a link: the list waits
// 8 s for the disk) is never made to run meanwhile:
//   (M) "Verify File, resumed during its check": the check runs it (libtorrent checks a paused torrent only when it runs)
//       and pauses it at its end (pauseAfterCheck); its row's resume right after (activate, a stream) did clear that, and
//       the hold only noted the run: after the check it ran and served the file. Now: 0 bytes served, paused after the check
//   (L) "switch to I2P": its snapshot shows it as before the hold (running); the other session added it running. Refused
// when the list is taken (the same file) it runs again, and a second node gets it whole
void TstBtCmdOrder::heldForTheListServesNothing_data()
{
    QTest::addColumn<bool>("i2p");
    QTest::newRow("Verify File, resumed during its check") << false;
    QTest::newRow("switch to I2P") << true;
}

void TstBtCmdOrder::heldForTheListServesNothing()
{
#ifdef Q_OS_WIN
    QSKIP("a folder link is made with the shell on Windows");
#else
    QFETCH(bool, i2p);
    const QString root = freshDir(QStringLiteral("cmdorder-held-%1").arg(int(i2p)));
    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    implOf(a)->setI2pSwitchDelay(0, 0);
    const Made m = seededOne(a, root, i2p ? 78 : 77);
    const QString folder = QFileInfo(m.files.first()).absolutePath();
    QVERIFY(QFile::link(folder, root + QStringLiteral("/linked")));
    const QString spelled = root + QStringLiteral("/linked/") + QFileInfo(m.files.first()).fileName();
    a.plugin->setSharedFiles({sharedOne(m.files.first())});
    QVERIFY(listTaken());
    QTest::qWait(500);   // its file noted as shared by the session
    QVERIFY(implOf(a)->runsForTests(m.id));
    const qint64 upBefore = a.snap(m.id).uploadedBytes;
    mx::bt::BtPlugin::setSlowPathsForTests(8000000);
    QElapsedTimer t;
    t.start();
    a.plugin->setSharedFiles({sharedOne(spelled)});
    const bool held = QTest::qWaitFor([&] { return !implOf(a)->runsForTests(m.id); }, 2000);
    QTest::qWait(500);   // (its snapshot after the hold)
    bool switched = false;
    if (i2p) {
        switched = a.be->setTorrentI2pMode(m.id, mx::I2pMode::Only);
        QTest::qWait(1500);
    } else {
        a.be->recheck(m.id, mx::TorrentBackend::RecheckNothingFetched | mx::TorrentBackend::RecheckMayRepair);   // Verify File
        a.be->resumeTorrent(m.id);   // its row's resume, while the check runs
    }
    QString err;
    QCOMPARE(b.be->addTorrent(QString(), m.torrent, root + QStringLiteral("/b-data"), false, {}, &err), m.id);
    b.ctl->addPeer(m.id, a.endpoint());
    while (t.elapsed() < 5500 && b.snap(m.id).totalDone == 0)
        QTest::qWait(100);
    const qint64 got = b.snap(m.id).totalDone;
    const bool waited = mx::btListsWaitingForTests() > 0;
    const bool runs = implOf(a)->runsForTests(m.id);
    qInfo("held for the list (it still waits %d): held %d, switched to I2P %d, runs %d, the other node got %lld bytes in %lld ms", int(waited),
          int(held), int(switched), int(runs), got, t.elapsed());
    QVERIFY(held);
    QVERIFY2(waited, "the window was not tested: the list was taken already");
    QVERIFY2(!switched, "the I2P switch of a torrent held for the list was not refused");
    QCOMPARE(got, qint64(0));
    QVERIFY(!runs);
    mx::bt::BtPlugin::setSlowPathsForTests(0);
    QVERIFY(listTaken());
    QVERIFY2(QTest::qWaitFor([&] { return implOf(a)->runsForTests(m.id); }, 10000), "the hold ended (the same file): it does not run");
    QVERIFY(a.snap(m.id).notSeeding.isEmpty());
    QCOMPARE(a.be->torrentI2pMode(m.id), mx::I2pMode::Off);
    b.ctl->addPeer(m.id, a.endpoint());
    int tick = 0;
    QVERIFY2(QTest::qWaitFor([&] {
        if (++tick % 50 == 0) b.ctl->addPeer(m.id, a.endpoint());
        return b.snap(m.id).finished;
    }, 30000), qPrintable(b.snap(m.id).statusText));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(m.id).uploadedBytes > upBefore; }, 15000));   // (its snapshot comes a little later)
    a.plugin->stop();
    b.plugin->stop();
#endif
}

#else
class TstBtCmdOrder : public QObject {
    Q_OBJECT
private slots:
    void devBuildsOnly() { QSKIP("BtPlugin::knownForTests is in builds with MX_TEST_HOOKS only"); }
};
#endif

QTEST_MAIN(TstBtCmdOrder)
#include "tst_bt_cmdorder.moc"
