// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: [readd-617] a torrent removed and added again (the same info hash) before the worker's reports of the removed
// one have come. Every report of the worker names the add it is of; a report of an earlier add never touches the newer
// one, and the newer one goes to libtorrent only once libtorrent has let the removed one go (its files deleted, when
// they go). The worker is held up with the session-thread mechanism (a semaphore on its thread), and a removal report
// is made late with BtPlugin::setLateRemovalsForTests (dev builds, MX_TEST_HOOKS): every row waits for events, none
// for a time.
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QProcess>
#include <QtCore/QSemaphore>
#include <cstring>
#include <thread>

#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

#include "bt_test_util.h"
#include "bt_plugin_impl.h"   // sessionThread(), afterSessionThread(), setLateRemovalsForTests()
#include "fake_dht.h"         // [readd-617] r5: leavingAddIsQuiet
#include "mx/file_identity.h"  // [readd-617] r6: a note of left names made by hand

using namespace bttest;
using namespace mx;

namespace {

const QString kName = QStringLiteral("Sample Show - Episode 7.bin");
constexpr int kWaitMs = 120000;   // generous: each wait ends at its event

// the worker held up (as on a loaded machine): what is sent to it waits until release() (as tst_i2p_privacy.cpp HeldWorker;
// the semaphores outlive this object: the worker may wake after it is gone)
struct HeldWorker {
    std::shared_ptr<QSemaphore> held = std::make_shared<QSemaphore>(), go = std::make_shared<QSemaphore>();
    QObject *ctx = nullptr;
    explicit HeldWorker(bt::BtPlugin *p)
    {
        ctx = new QObject;
        ctx->moveToThread(p->sessionThread());
        QMetaObject::invokeMethod(ctx, [held = held, go = go] { held->release(); go->acquire(); }, Qt::QueuedConnection);
    }
    bool wait() { return held->tryAcquire(1, 60000); }   // until the worker sits in it (what was queued before is done)
    void release()
    {
        if (!ctx) return;
        go->release();
        ctx->deleteLater();
        ctx = nullptr;
    }
    ~HeldWorker() { release(); }
};

bt::BtPlugin *btOf(const Node &n) { return dynamic_cast<bt::BtPlugin *>(n.plugin.get()); }

// until the worker has done everything sent to it before, and the main thread everything the worker reported meanwhile
bool settled(Node &n)
{
    bool done = false;
    btOf(n)->afterSessionThread([&done] { done = true; });
    return QTest::qWaitFor([&] { return done; }, kWaitMs);
}

// a torrent of one file in dir (made there), the file's SHA-1
QByteArray oneFileTorrent(const QString &dir, quint32 seed, QByteArray *sha1 = nullptr, qint64 size = 4 * 1024 * 1024 + 777)
{
    const QString path = dir + QLatin1Char('/') + kName;
    makeFile(path, size, seed);
    if (sha1)
        *sha1 = sha1File(path);
    return makeTorrent(path, 64 * 1024);
}

// [readd-617] round 2: a tuning of the worker (dev builds, read when the plugin is made: Node::create()) for one row
struct EnvFor {
    QByteArray name;
    EnvFor(const char *n, const QByteArray &v) : name(n) { qputenv(n, v); }
    ~EnvFor() { qunsetenv(name.constData()); }
};

// [readd-617] round 2: until the worker has looked at what waits for libtorrent (as its watchdog does) and pred holds
template <typename P> bool lookUntil(Node &n, P pred)
{
    return QTest::qWaitFor([&] {
        if (pred())
            return true;
        btOf(n)->lookAtLeavingNowForTests();
        QTest::qWait(20);
        return pred();
    }, kWaitMs);
}

// [readd-617] r4: a torrent of two files in "first" ("Sample Show": Episode 7 and 8) that a rename gives other names
// (Episode 21 and 22); its .torrent is kept beside, for a child process
struct Show {
    QString root, first, second, profile;
    const QString top = QStringLiteral("Sample Show");
    QString e7, e8, e21, e22;
    QByteArray torrent;
    QString id;
    Show(const QString &name, quint32 seed, bool fresh = true)
    {
        root = fresh ? freshDir(name) : name;
        first = root + QStringLiteral("/first");
        second = root + QStringLiteral("/second");
        profile = root + QStringLiteral("/a");
        e7 = top + QStringLiteral("/Sample Show - Episode 7.bin");
        e8 = top + QStringLiteral("/Sample Show - Episode 8.bin");
        e21 = top + QStringLiteral("/Sample Show - Episode 21.bin");
        e22 = top + QStringLiteral("/Sample Show - Episode 22.bin");
        if (fresh) {
            QDir().mkpath(second);
            makeFile(first + QLatin1Char('/') + e7, 300 * 1024 + 11, seed);
            makeFile(first + QLatin1Char('/') + e8, 200 * 1024 + 7, seed + 1);
            torrent = makeTorrent(first + QLatin1Char('/') + top, 64 * 1024);
            QFile f(root + QStringLiteral("/show.torrent"));
            if (f.open(QIODevice::WriteOnly))
                f.write(torrent);
        } else {
            QFile f(root + QStringLiteral("/show.torrent"));
            if (f.open(QIODevice::ReadOnly))
                torrent = f.readAll();
        }
        id = infoHashOf(torrent);
    }
    bool at(const QString &rel) const { return QFileInfo::exists(first + QLatin1Char('/') + rel); }
    // the record of the torrent in the profile (empty: none)
    QJsonObject record() const
    {
        QFile f(profile + QStringLiteral("/bt/torrents/") + id + QStringLiteral(".json"));
        return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object() : QJsonObject();
    }
    bool removalWritten() const { return record().value(QStringLiteral("afterRename")).toInt() & 1; }
    QString recordSavePath() const { return QDir::cleanPath(record().value(QStringLiteral("savePath")).toString()); }
    // what the folder of the torrents holds of it, other than its record, .torrent and resume data
    QStringList leftOver() const
    {
        QStringList out;
        const QStringList all = QDir(profile + QStringLiteral("/bt/torrents")).entryList({id + QStringLiteral("*"), QStringLiteral(".") + id + QStringLiteral("*")},
                                                                                          QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
        for (const QString &f : all)
            if (f != id + QStringLiteral(".json") && f != id + QStringLiteral(".torrent") && f != id + QStringLiteral(".fastresume"))
                out << f;
        return out;
    }
};

// [readd-617] r4: the add of the show finished, then (the worker held up) its two files renamed, its removal and the add
// of the id again to `to`: the removal and that add wait for the rename
bool renameRemoveReadd(Node &a, const Show &s, const QString &to)
{
    QString err;
    if (a.be->addTorrent({}, s.torrent, s.first, false, {}, &err) != s.id)
        return false;
    if (!QTest::qWaitFor([&] { return a.snap(s.id).finished; }, kWaitMs) || !settled(a))
        return false;
    HeldWorker hold(btOf(a));
    if (!hold.wait())
        return false;
    if (!a.be->renameTorrentFiles(s.id, {{0, s.e21}, {1, s.e22}}, &err))
        return false;
    a.be->removeTorrent(s.id, false);
    return a.be->addTorrent({}, s.torrent, to, false, {}, &err) == s.id;
}

// [readd-617] r4: the child process of the kill-point rows (tst_bt_readd --child <root> <to> <quit>): renameRemoveReadd,
// then, with quit, the end once the first file is renamed; a crash seam of the environment ends it (exit code 3)
int runChild(const QString &root, const QString &to, bool quit)
{
    const Show s(root, 0, false);
    Node a(s.profile);
    a.create();
    if (!a.start() || !renameRemoveReadd(a, s, to))
        return 1;
    if (quit) {
        if (!QTest::qWaitFor([&] { return s.at(s.e21); }, kWaitMs))
            return 1;
        settled(a);
        a.destroy();
        return 0;
    }
    QTest::qWait(90000);
    return 0;
}

// [rev-readd-617 r4] a child that only starts the profile of the show (a crash seam of the environment ends it, exit 3)
int runStartChild(const QString &root)
{
    const Show s(root, 0, false);
    Node a(s.profile);
    a.create();
    if (!a.start())
        return 1;
    QTest::qWait(90000);
    return 0;
}

bool crashStartChild(const Show &s, const QList<QPair<QByteArray, QByteArray>> &env)
{
    QProcess child;
    child.setProcessChannelMode(QProcess::ForwardedChannels);
    QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
    for (const auto &kv : env)
        e.insert(QString::fromLatin1(kv.first), QString::fromLatin1(kv.second));
    child.setProcessEnvironment(e);
    child.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--start-child"), s.root});
    if (!child.waitForStarted())
        return false;
    if (!QTest::qWaitFor([&] { return child.state() == QProcess::NotRunning; }, 150000))
        return false;
    return child.exitStatus() == QProcess::NormalExit && child.exitCode() == 3;
}

bool crashChild(const Show &s, const QString &to, bool quit, const QList<QPair<QByteArray, QByteArray>> &env)
{
    QProcess child;
    child.setProcessChannelMode(QProcess::ForwardedChannels);
    QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
    for (const auto &kv : env)
        e.insert(QString::fromLatin1(kv.first), QString::fromLatin1(kv.second));
    child.setProcessEnvironment(e);
    child.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--child"), s.root, to, quit ? QStringLiteral("1") : QStringLiteral("0")});
    if (!child.waitForStarted())
        return false;
    if (!QTest::qWaitFor([&] { return child.state() == QProcess::NotRunning; }, 150000))
        return false;
    return child.exitStatus() == QProcess::NormalExit && child.exitCode() == 3;
}

// [readd-617] r5: the note of the names an add removed without its files left them under (Worker::writeLeftNames)
bool leftNote(const Show &s)
{
    return QFileInfo::exists(s.profile + QStringLiteral("/bt/torrents/") + s.id + QStringLiteral(".leftnames"));
}

// [readd-617] r5: a child that starts the profile of the show and adds it as the row does (in its first folder); a crash
// seam of the environment ends it (exit code 3)
int runAddChild(const QString &root)
{
    const Show s(root, 0, false);
    Node a(s.profile);
    a.create();
    if (!a.start(kWaitMs))
        return 1;
    QString err;
    if (a.be->addTorrent({}, s.torrent, s.first, false, {}, &err) != s.id)
        return 1;
    QTest::qWait(90000);
    return 0;
}

bool crashAddChild(const Show &s, const QList<QPair<QByteArray, QByteArray>> &env)
{
    QProcess child;
    child.setProcessChannelMode(QProcess::ForwardedChannels);
    QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
    for (const auto &kv : env)
        e.insert(QString::fromLatin1(kv.first), QString::fromLatin1(kv.second));
    child.setProcessEnvironment(e);
    child.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--add-child"), s.root});
    if (!child.waitForStarted())
        return false;
    if (!QTest::qWaitFor([&] { return child.state() == QProcess::NotRunning; }, 150000))
        return false;
    return child.exitStatus() == QProcess::NormalExit && child.exitCode() == 3;
}

// [readd-617] r5: a start after cutAtQuit: the rest of the rename ends, the add before leaves (told to nobody), no row
// adds the torrent again in this session
bool leaveAtStart(const Show &s)
{
    Node b(s.profile);
    b.create();
    if (!b.start(kWaitMs))
        return false;
    if (!QTest::qWaitFor([&] { return s.at(s.e21) && s.at(s.e22) && s.record().isEmpty(); }, kWaitMs) || !settled(b))
        return false;
    return !b.be->torrents().contains(s.id);
}

// [readd-617] r6: the names a snapshot shows for the files of a renamed torrent, as the engine's row keeps them
// (Download::readTorrentNames: the indexes of origPaths, '/')
QMap<int, QString> namesOf(const mx::TorrentSnapshot &sn)
{
    QMap<int, QString> out;
    for (auto it = sn.origPaths.cbegin(); it != sn.origPaths.cend(); ++it)
        if (it.key() >= 0 && it.key() < sn.files.size())
            out.insert(it.key(), QDir::fromNativeSeparators(sn.files.at(it.key()).path));
    return out;
}

// [readd-617] r6 (review G3): what the engine's row does with a snapshot that says namesUntold (Download::syncTorrentNames):
// it follows the names and confirms the ones it has (TorrentBackend::torrentNamesTaken)
bool engineTakesNames(Node &n, const QString &id)
{
    if (!QTest::qWaitFor([&] { return n.snap(id).namesUntold; }, kWaitMs))
        return false;
    n.be->torrentNamesTaken(id, namesOf(n.snap(id)));
    return true;
}

// [readd-617] r6: the note of left names of the show, read and written by hand
QJsonObject readNote(const Show &s)
{
    QFile f(s.profile + QStringLiteral("/bt/torrents/") + s.id + QStringLiteral(".leftnames"));
    return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object() : QJsonObject();
}

bool writeNote(const Show &s, const QJsonObject &note)
{
    QFile f(s.profile + QStringLiteral("/bt/torrents/") + s.id + QStringLiteral(".leftnames"));
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(QJsonDocument(note).toJson()) > 0;
}

QStringList pathsOf(const mx::TorrentSnapshot &sn)
{
    QStringList out;
    for (const auto &f : sn.files)
        out << QDir::fromNativeSeparators(f.path);
    return out;
}

QByteArray wholeFile(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// [readd-617] r5: a tracker of this test's own: the announces of each info hash other than "stopped", answered with one
// peer (CountingPeer)
class CountingTracker : public QTcpServer {
public:
    QHash<QByteArray, int> announces;
    QHostAddress peer;
    quint16 peerPort = 0;
    bool start(const QHostAddress &at)
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    s->setProperty("got", s->property("got").toByteArray() + s->readAll());
                    const QByteArray got = s->property("got").toByteArray();
                    if (!got.contains("\r\n\r\n"))
                        return;
                    const QByteArray query = got.left(got.indexOf('\n')).split(' ').value(1).split('?').value(1);
                    QByteArray hash, event;
                    for (const QByteArray &kv : query.split('&')) {
                        if (kv.startsWith("info_hash="))
                            hash = QByteArray::fromPercentEncoding(kv.mid(10));
                        else if (kv.startsWith("event="))
                            event = kv.mid(6);
                    }
                    if (hash.size() == 20 && event != "stopped")
                        ++announces[hash];
                    const quint32 ip = peer.toIPv4Address();
                    const char compact[6] = {char(ip >> 24), char(ip >> 16), char(ip >> 8), char(ip), char(peerPort >> 8), char(peerPort)};
                    const QByteArray body = "d8:intervali30e5:peers6:" + QByteArray(compact, 6) + "e";
                    s->write("HTTP/1.0 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    s->disconnectFromHost();
                });
            }
        });
        return listen(at);
    }
    QString url() const { return QStringLiteral("http://%1:%2/announce").arg(serverAddress().toString()).arg(serverPort()); }
};

// [readd-617] r5: a peer that only notes the info hash of each BitTorrent handshake that reaches it
class CountingPeer : public QTcpServer {
public:
    QHash<QByteArray, int> handshakes;
    bool start(const QHostAddress &at)
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    s->setProperty("got", s->property("got").toByteArray() + s->readAll());
                    const QByteArray got = s->property("got").toByteArray();
                    if (got.size() < 48 || s->property("seen").toBool())
                        return;
                    s->setProperty("seen", true);
                    ++handshakes[got.mid(28, 20)];
                    s->disconnectFromHost();
                });
            }
        });
        return listen(at);
    }
};

// [readd-617] r5: a handshake for info hash `hash` to the program's port from `from`: whether it answers with its own
bool answersHandshake(const QHostAddress &from, const QHostAddress &to, quint16 port, const QByteArray &hash)
{
    QTcpSocket s;
    if (!s.bind(from))
        return false;
    s.connectToHost(to, port);
    if (!s.waitForConnected(10000))
        return false;
    s.write(QByteArray("\x13" "BitTorrent protocol", 20) + QByteArray(8, '\0') + hash + QByteArray("-ZZ0000-") + QByteArray(12, 'z'));
    QByteArray got;
    QElapsedTimer w;
    w.start();
    while (got.size() < 20 && s.state() == QAbstractSocket::ConnectedState && w.elapsed() < 20000) {
        if (s.waitForReadyRead(1000) || s.bytesAvailable() > 0)
            got += s.readAll();
    }
    got += s.readAll();
    return got.startsWith(QByteArray("\x13" "BitTorrent protocol", 20));
}

} // namespace

class TstBtReadd : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { mx::registerMetaTypes(); }
    void lateRemovalKeepsNewTorrent();
    void removeWithFilesThenAddAtOnce();
    void addOfRemovedOneComesLate();
    void lateReportsOfRemovedOne();
    void addedAgainWhileItsRemovalWaitsForARename();
    // [rev-readd-617] the reviewer's rows
    void revRemovalOfWaitingAddNotToldBeforeEarlierLeft();
    void revRemovalOfReaddWaitingBehindRenameNotToldFirst();
    void revRemoveAddRemoveAddLastAddWins();
    void revRemoveWithoutFilesAddAtOnceAdoptsFiles();
    void revQuitWhileAddWaitsRestoredAtStart();
    void revSaveOfRemovedOneNotWrittenForWaitingAdd();
    // [readd-617] round 2
    void leavesWithoutItsRemovedAlert();
    void newAddWaitsForTheDeleteOfTheOneBefore();
    void renameAlertLostReaddGoesOn();
    void quitWhileReaddWaitsBehindRename();
    void commandsForReaddWaitingBehindRename();
    void finishedOfRemovedOneNotTakenForReadd();
    void snapshotOfRemovedOneNotTakenForReadd();
    // [rev-readd-617 r2] the reviewer's rows, round 2
    void revCommandsForCancelledReaddNeverReachTheOneBefore();
    void revPauseOfTheOneBeforeNotTakenByReadd();
    // [readd-617] round 3
    void removedAlertOfEarlierAddNotTakenByAddInFlight();
    void readdWaitsPastWatchTimeWhileFilesAreDeleted();
    void quitInMiddleOfRenameLeavesNoNameNobodyTracks();
    void quitWhileOneBeforeDownloadsKeepsReaddRecord();
    void commandsForRemovedOneWhoseTorrentIsGone();
    void quitWhileDropWaitsLeavesNothingOfTheOneBefore();
    // [rev-readd-617 r3] the reviewer's rows, round 3
    void revQuitUndoNeverOverwritesAFileOfTheUser();
    void revQuitUndoKeepsAnEmptyFolderOfTheUser();
    // [readd-617] round 4
    void killPoints_data();
    void killPoints();
    void quitWhileReaddWaitsBehindRenameThatNeverEnds();
    void cutRenameAtQuitReaddTakesTheNewNames();
    void renameUndoKeepsAnEmptyFolderOfTheUser();
    void readdWaitsWhileTheOneBeforeIsStillInLibtorrent();
    void removedAlertOfEarlierAddNotTakenByRemovedAddSince();
    void removedAlertOfEarlierAddNotTakenByDropOfAddSince();
    void rowlessReaddedLeavesNoPartFile();
    // [rev-readd-617 r4] the reviewer's rows, round 4
    void revRebaseKeptAcrossAQuitBeforeTheRowAdds();
    void revRebaseKeptWhenTheStartIsKilledAfterTheRenameRecord();
    void revTwoStartsKilledInARowConverge();
    void revReaddWithItsOwnNamesKeepsThem();
    void revReaddInAnotherFolderTakesNoRenamedNames();
    void revFailedRestAtStartStillLeaves();
    // [rev-readd-617 r5] the reviewer's rows, round 5
    void revStaleNoteNeverAdoptsAFileOfTheUser();
    // [readd-617] r5
    void noteKillPoints_data();
    void noteKillPoints();
    void notesOfTorrentsNoRowHasGo();
    void leavingAddNeverWaitsToStart();
    void leavingAddIsQuiet_data();
    void leavingAddIsQuiet();
    // [readd-617] r6
    void leftNameTakenOnlyForTheFileItLeft_data();
    void leftNameTakenOnlyForTheFileItLeft();
    void leftNameNeverTwoFilesUnderOneName();
    void leftNameKeepsTheNameRules_data();
    void leftNameKeepsTheNameRules();
    void renameKeepsTheNameRules();
    void namesStayUntoldUntilTheRowTakesThem();

private:
    void nextStartAddsAgain(const Show &s, const QString &to, bool hidden);
    void takesTheNewNames(Node &c, const Show &s, const QStringList &renamed);
};

// the reported bug: the worker's report that the removed add left comes after the id was added again. It must not take
// the new torrent away (on 6.16 it deleted its snapshot, and the worker's "added" of the new one was then dropped as
// "removed in the meantime": the new torrent ran in libtorrent, unseen)
void TstBtReadd::lateRemovalKeepsNewTorrent()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (BtPlugin::setLateRemovalsForTests)");
#else
    const QString root = freshDir(QStringLiteral("readd1"));
    const QString dir = root + QStringLiteral("/dl");
    const QByteArray torrent = oneFileTorrent(dir, 71);
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.added.contains(id) && a.snap(id).finished; }, kWaitMs));

    btOf(a)->setLateRemovalsForTests(true);
    a.be->removeTorrent(id, false);
    QVERIFY(!a.be->torrents().contains(id));
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->lateRemovalsHeld() == 1; }, kWaitMs), "the worker never said that it left");
    QVERIFY(a.removed.isEmpty());
    QCOMPARE(a.be->addTorrent({}, torrent, dir, false, {}, &err), id);   // the held report comes right after this add
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 1; }, kWaitMs));   // the engine is told of the removal
    QCOMPARE(btOf(a)->lateRemovalsHeld(), 0);
    btOf(a)->setLateRemovalsForTests(false);
    QVERIFY2(a.be->torrents().contains(id), "a late removal report took the torrent added since away");
    QVERIFY2(QTest::qWaitFor([&] { return a.added.count(id) == 2; }, kWaitMs), "the worker's add of the new torrent was dropped");
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(dir));
    QVERIFY(settled(a));
    QCOMPARE(a.removed.size(), 1);
    QVERIFY(a.be->torrents().contains(id));

    // and its own removal is its own
    a.be->removeTorrent(id, false);
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 2; }, kWaitMs));
    QVERIFY(a.be->torrents().isEmpty());
    QVERIFY2(QFileInfo::exists(dir + QLatin1Char('/') + kName), "removed without its files, the file went");
#endif
}

// point 3: removed WITH its files, and added again to the same folder at once (in the same turn). libtorrent deletes the
// files of the removed one asynchronously: the new one must not be given to libtorrent before that delete has run (or
// the delete takes what the new one has, or the new one takes the old files as its own and then loses them). The
// engine is told of the removal (on 6.16 it never was: it waited for it to delete what it may and to add a download's
// torrent again). The new one starts from nothing and downloads everything again; nothing of it is lost
void TstBtReadd::removeWithFilesThenAddAtOnce()
{
    const QString root = freshDir(QStringLiteral("readd2"));
    const QString share = root + QStringLiteral("/share"), dl = root + QStringLiteral("/dl");
    QByteArray sha1;
    const QByteArray torrent = oneFileTorrent(share, 72, &sha1);
    const QString file = dl + QLatin1Char('/') + kName;
    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, share, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QCOMPARE(b.be->addTorrent({}, torrent, dl, false, {}, &err), id);
    btOf(b)->addPeer(id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.finished.contains(id); }, kWaitMs));
    QCOMPARE(sha1File(file), sha1);

    QStringList order;
    connect(b.ev, &TorrentEvents::torrentRemoved, this, [&](const QString &i) { if (i == id) order << QStringLiteral("removed"); });
    connect(b.ev, &TorrentEvents::torrentAdded, this, [&](const QString &i) { if (i == id) order << QStringLiteral("added"); });
    b.be->removeTorrent(id, true);
    QCOMPARE(b.be->addTorrent({}, torrent, dl, true, {}, &err), id);   // paused: what it finds there shows at its add
    QVERIFY2(QTest::qWaitFor([&] { return order.contains(QStringLiteral("removed")); }, kWaitMs),
             "the engine was never told that the removed torrent left");
    QVERIFY(QTest::qWaitFor([&] { return order.contains(QStringLiteral("added")); }, kWaitMs));
    QCOMPARE(order, (QStringList{QStringLiteral("removed"), QStringLiteral("added")}));
    QVERIFY(settled(b));
    QVERIFY2(!QFileInfo::exists(file), "the file of the removed torrent was not deleted");
    QCOMPARE(b.snap(id).have.count(true), 0);
    QVERIFY(!b.snap(id).finished);

    // the new one downloads again, and what it has stays
    b.finished.clear();
    b.be->resumeTorrent(id);
    btOf(b)->addPeer(id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.finished.contains(id); }, kWaitMs));
    QVERIFY(settled(b));
    QCOMPARE(sha1File(file), sha1);
    QCOMPARE(b.snap(id).have.count(true), b.snap(id).numPieces);
    QCOMPARE(order.count(QStringLiteral("removed")), 1);
    QVERIFY(b.be->torrents().contains(id));
}

// the add of the removed one was still on its way in libtorrent when the id was added again (to another folder): its
// add alert must not be taken for the new one (on 6.16 the new one got the old one's handle and ran in the old folder,
// and the old one never left)
void TstBtReadd::addOfRemovedOneComesLate()
{
    const QString root = freshDir(QStringLiteral("readd3"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(first);
    const QByteArray torrent = oneFileTorrent(second, 73);   // complete in the second folder only
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, false, {}, &err), id);
    }   // the worker takes the three in one go: the first add is in libtorrent's queue when the second comes
    const QString id = infoHashOf(torrent);
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.size() == 1; }, kWaitMs), "the removed one never left");
    QVERIFY2(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs),
             qPrintable(QStringLiteral("not complete in the second folder: in ") + a.snap(id).savePath));
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY(settled(a));
    QCOMPARE(a.removed.size(), 1);
    QCOMPARE(a.added.count(id), 1);
    QVERIFY(QDir(first).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).isEmpty());
}

// reports the worker made of the removed one before it went (an answer to a tracker list ask, the snapshot of a drop
// answered at once) reach the main thread after the id was added again: they must not be taken for the new one (on
// 6.16 the engine got the removed one's tracker list for the new one, and the removed one's snapshot, finished in its
// folder, was the new one's until the new one's own came). The new one's own reports still come
void TstBtReadd::lateReportsOfRemovedOne()
{
    const QString root = freshDir(QStringLiteral("readd4"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    const QByteArray torrent = oneFileTorrent(first, 74);
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    int trackerLists = 0;
    connect(a.ev, &TorrentEvents::torrentTrackers, this, [&](const QString &i, const mx::TorrentTrackers &) { if (i == id) ++trackerLists; });
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        QVERIFY(a.be->requestTrackers(id));   // answered by the worker at once
        a.be->dropFiles(id, {0});             // a wanted file: "nothing to drop", its snapshot at once
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        QVERIFY(!a.snap(id).finished);
    }
    QVERIFY(settled(a));   // the worker answered both before it removed the first add; the main thread has them
    QCOMPARE(trackerLists, 0);
    QVERIFY2(!a.snap(id).finished, "the removed one's snapshot was taken for the new one");
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 1 && a.added.count(id) == 2; }, kWaitMs));
    QVERIFY(settled(a));
    QVERIFY(!a.snap(id).finished);
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY(a.be->requestTrackers(id));   // the new one's own answer comes
    QVERIFY(QTest::qWaitFor([&] { return trackerLists == 1; }, kWaitMs));
}

// the removal waits for a rename of its files to end (the worker's removal follows it), and the id is added again
// meanwhile: the new add follows the removal (on 6.16 the worker dropped it as a duplicate, then told the removal,
// which took the new torrent away), and the answer to the removed one's rename is not taken for the new one
void TstBtReadd::addedAgainWhileItsRemovalWaitsForARename()
{
    const QString root = freshDir(QStringLiteral("readd5"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    const QByteArray torrent = oneFileTorrent(first, 75);
    const QString renamed = QStringLiteral("Sample Show - Episode 8.bin");
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    int renameAnswers = 0;
    connect(a.ev, &TorrentEvents::torrentRenamed, this, [&](const QString &i, bool, const QString &) { if (i == id) ++renameAnswers; });
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        QVERIFY2(a.be->renameTorrentFiles(id, {{0, renamed}}, &err), qPrintable(err));
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.size() == 1; }, kWaitMs), "the removed one never left");
    QVERIFY2(a.be->torrents().contains(id), "the removal took the torrent added since away");
    QVERIFY2(QTest::qWaitFor([&] { return a.added.count(id) == 2; }, kWaitMs), "the new add never reached libtorrent");
    QVERIFY(settled(a));
    QCOMPARE(renameAnswers, 0);
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY(!a.snap(id).finished);
    QVERIFY2(QFileInfo::exists(first + QLatin1Char('/') + renamed), "the rename the removed one ran did not end");
    QVERIFY(!QFileInfo::exists(first + QLatin1Char('/') + kName));
    QCOMPARE(a.removed.size(), 1);
}

// [rev-readd-617] removed (add 1), added again (add 2, which waits in the worker until libtorrent has let add 1 go),
// and removed again before that. "torrentRemoved" tells the engine that libtorrent has let the torrent go (its files
// closed): the engine then runs the delete of the download it removed (engine.cpp torrentGone -> flushPendingDelete),
// and only once (removingTorrents.remove). The removal of add 2, which never was in libtorrent, must not be told while
// add 1 still is. The worker is held a second time right after the three commands, before it can take libtorrent's
// alerts: nothing it reports by then may be a removal
void TstBtReadd::revRemovalOfWaitingAddNotToldBeforeEarlierLeft()
{
    const QString root = freshDir(QStringLiteral("rreadd1"));
    const QString dir = root + QStringLiteral("/dl");
    const QByteArray torrent = oneFileTorrent(dir, 81);
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.added.contains(id) && a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    std::unique_ptr<HeldWorker> second;
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, false);                             // add 1 leaves: libtorrent's alert comes later
        QCOMPARE(a.be->addTorrent({}, torrent, dir, true, {}, &err), id);   // add 2 waits for it
        a.be->removeTorrent(id, false);                             // add 2 goes, never having been in libtorrent
        second = std::make_unique<HeldWorker>(btOf(a));             // queued behind the three, before any alert
    }
    QVERIFY(second->wait());   // the worker has done the three; what it reported is on its way here
    QTest::qWait(200);
    QVERIFY2(a.removed.isEmpty(), "a removal was told while the add before it was still in libtorrent (alerts not taken yet)");
    second->release();
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 2; }, kWaitMs));
    QVERIFY(settled(a));
    QCOMPARE(a.removed.size(), 2);
    QVERIFY(a.be->torrents().isEmpty());
    QVERIFY(QFileInfo::exists(dir + QLatin1Char('/') + kName));
}

// [rev-readd-617] as above, with the removal of add 1 waiting behind a rename of its files (Worker::Torrent::readd): the
// add 2 that waits for it is removed meanwhile. That removal must not be told before add 1 has left libtorrent either
void TstBtReadd::revRemovalOfReaddWaitingBehindRenameNotToldFirst()
{
    const QString root = freshDir(QStringLiteral("rreadd2"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    const QByteArray torrent = oneFileTorrent(first, 82);
    const QString renamed = QStringLiteral("Sample Show - Episode 9.bin");
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    std::unique_ptr<HeldWorker> hold2;
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        QVERIFY2(a.be->renameTorrentFiles(id, {{0, renamed}}, &err), qPrintable(err));
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        a.be->removeTorrent(id, false);
        hold2 = std::make_unique<HeldWorker>(btOf(a));   // before any alert (the rename's included)
    }
    QVERIFY(hold2->wait());
    QTest::qWait(200);
    QVERIFY2(a.removed.isEmpty(), "a removal was told while add 1 still renamed its files in libtorrent (alerts not taken yet)");
    hold2->release();
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 2; }, kWaitMs));
    QVERIFY(settled(a));
    QCOMPARE(a.removed.size(), 2);
    QVERIFY(a.be->torrents().isEmpty());
    QVERIFY2(QFileInfo::exists(first + QLatin1Char('/') + renamed), "the rename the removed one ran did not end");
}

// [rev-readd-617] remove, add, remove, add before any alert: each removal told once, the last add is the torrent (in its
// own folder, complete there), nothing of the others stays
void TstBtReadd::revRemoveAddRemoveAddLastAddWins()
{
    const QString root = freshDir(QStringLiteral("rreadd3"));
    const QString first = root + QStringLiteral("/first"), mid = root + QStringLiteral("/mid"), last = root + QStringLiteral("/last");
    QDir().mkpath(first);
    QDir().mkpath(mid);
    const QByteArray torrent = oneFileTorrent(last, 83);   // complete in the last folder only
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, true, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.added.contains(id); }, kWaitMs));
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, mid, true, {}, &err), id);
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, last, false, {}, &err), id);
    }
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 2; }, kWaitMs));
    QVERIFY2(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs),
             qPrintable(QStringLiteral("the last add is not complete in its folder: in ") + a.snap(id).savePath));
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(last));
    QVERIFY(settled(a));
    QCOMPARE(a.removed.size(), 2);
    QCOMPARE(a.added.count(id), 2);   // the first add and the last
    QVERIFY(a.be->torrents().contains(id));
    QVERIFY(QDir(first).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).isEmpty());
    QVERIFY(QDir(mid).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).isEmpty());
}

// [rev-readd-617] removed WITHOUT its files and added again to the same folder at once: the new add takes the complete
// file as it is (no download, nothing deleted), the removal told once, the new one's "added" and "finished" come
void TstBtReadd::revRemoveWithoutFilesAddAtOnceAdoptsFiles()
{
    const QString root = freshDir(QStringLiteral("rreadd4"));
    const QString dir = root + QStringLiteral("/dl");
    QByteArray sha1;
    const QByteArray torrent = oneFileTorrent(dir, 84, &sha1);
    const QString file = dir + QLatin1Char('/') + kName;
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs));
    QVERIFY(settled(a));
    a.finished.clear();
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, dir, false, {}, &err), id);
    }
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 1; }, kWaitMs));
    QVERIFY2(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs), "the new add's \"finished\" never came");
    QVERIFY(settled(a));
    QCOMPARE(a.removed.size(), 1);
    QCOMPARE(a.added.count(id), 2);
    QVERIFY(a.snap(id).finished);
    QCOMPARE(a.snap(id).have.count(true), a.snap(id).numPieces);
    QCOMPARE(sha1File(file), sha1);
}

// [rev-readd-617] quit while the add waits for the removed one to leave libtorrent (removed with its files): at the next
// start the download is there (its record, .torrent and resume data were written at its add), in its folder
void TstBtReadd::revQuitWhileAddWaitsRestoredAtStart()
{
    const QString root = freshDir(QStringLiteral("rreadd5"));
    const QString dir = root + QStringLiteral("/dl"), other = root + QStringLiteral("/other");
    QDir().mkpath(other);
    const QByteArray torrent = oneFileTorrent(dir, 85);
    QString id;
    {
        Node a(root + QStringLiteral("/a"));
        a.create();
        QVERIFY(a.start());
        QString err;
        id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
        QVERIFY(settled(a));
        auto hold = std::make_unique<HeldWorker>(btOf(a));
        QVERIFY(hold->wait());
        a.be->removeTorrent(id, true);
        QCOMPARE(a.be->addTorrent({}, torrent, other, true, {}, &err), id);
        // the end of the session is queued behind the two (the destructor blocks), before libtorrent's alerts
        std::thread releaser([h = hold.get()] {
            QThread::msleep(500);
            h->go->release();
        });
        a.destroy();
        releaser.join();
        hold->ctx = nullptr;   // released above (the object goes with the thread)
    }
    Node b(root + QStringLiteral("/a"));
    b.create();
    QVERIFY(b.start());
    QVERIFY2(QTest::qWaitFor([&] { return b.be->torrents().contains(id); }, kWaitMs), "the add that waited at the quit was lost");
    QCOMPARE(QDir::cleanPath(b.snap(id).savePath), QDir::cleanPath(other));
    QVERIFY(QTest::qWaitFor([&] { return b.added.contains(id); }, kWaitMs));
}

// [rev-readd-617] point 4: a save of the resume data asked for the removed add (here by a change of its wanted files,
// Worker::setWantedFiles) is answered after the id was added again to another folder. The quit comes while the new add
// still waits (its own save never comes): its resume data on the disk must be its own (added at "second", nothing had),
// not the removed one's (complete in "first")
void TstBtReadd::revSaveOfRemovedOneNotWrittenForWaitingAdd()
{
    const QString root = freshDir(QStringLiteral("rreadd6"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    const QByteArray torrent = oneFileTorrent(first, 86);
    QString id;
    {
        Node a(root + QStringLiteral("/a"));
        a.create();
        QVERIFY(a.start());
        QString err;
        id = a.be->addTorrent({}, torrent, first, false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
        QVERIFY(settled(a));
        auto hold = std::make_unique<HeldWorker>(btOf(a));
        QVERIFY(hold->wait());
        a.be->setWantedFiles(id, {0});   // the worker asks libtorrent for its resume data at once
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        std::thread releaser([h = hold.get()] {
            QThread::msleep(500);
            h->go->release();
        });
        a.destroy();   // the end of the session queued behind the three: it waits for that save
        releaser.join();
        hold->ctx = nullptr;
    }
    Node b(root + QStringLiteral("/a"));
    b.create();
    QVERIFY(b.start());
    QVERIFY2(QTest::qWaitFor([&] { return b.be->torrents().contains(id); }, kWaitMs), "the add that waited at the quit was lost");
    QVERIFY(QTest::qWaitFor([&] { return b.added.contains(id); }, kWaitMs));
    QVERIFY(settled(b));
    QCOMPARE(QDir::cleanPath(b.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY2(!b.snap(id).finished, "the new add was restored with the removed one's resume data");
    QCOMPARE(b.snap(id).have.count(true), 0);
}

// [readd-617] round 2, F2: libtorrent's torrent_removed_alert of the removed add is lost (MX_TEST_READD_SWALLOW; a full
// alert queue drops alerts). The add since waits for it, but not for ever: the watchdog finds that libtorrent has let the
// removed one go (its handle is no longer valid) and the add goes on; the removal is told once, before the add's "added"
void TstBtReadd::leavesWithoutItsRemovedAlert()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_SWALLOW)");
#else
    const QString root = freshDir(QStringLiteral("readd6"));
    const QString dir = root + QStringLiteral("/dl");
    const QByteArray torrent = oneFileTorrent(dir, 76);
    Node a(root + QStringLiteral("/a"));
    {
        EnvFor swallow("MX_TEST_READD_SWALLOW", "removed");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs));
    QVERIFY(settled(a));
    a.finished.clear();
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, dir, false, {}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->readdSwallowedForTests() == 1; }, kWaitMs), "the removed alert never came");
    QVERIFY(settled(a));
    QVERIFY(a.removed.isEmpty());
    QCOMPARE(a.added.count(id), 1);   // the new add waits for the one before
    QVERIFY2(lookUntil(a, [&] { return a.removed.size() == 1; }), "the add since waits for a lost alert for ever");
    QVERIFY2(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs), "the add since never ran");
    QVERIFY(settled(a));
    QCOMPARE(a.removed.size(), 1);
    QCOMPARE(a.added.count(id), 2);
    QVERIFY(a.be->torrents().contains(id));
    QVERIFY(QFileInfo::exists(dir + QLatin1Char('/') + kName));
#endif
}

// [readd-617] round 2, F6 and F2: removed WITH its files and added again to the same folder at once; the delete's alert
// is lost. The new add must not reach libtorrent before libtorrent has let the removed one go: the delete would take
// what the new one has, or the new one would take the files being deleted for its own. libtorrent posts the new add's
// add alert before the delete's (its add runs before the delete job ends), so a new add given to libtorrent at once is
// "added" by the time the lost alert came. Then the watchdog sees the removed one gone and the new one goes on
void TstBtReadd::newAddWaitsForTheDeleteOfTheOneBefore()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_SWALLOW)");
#else
    const QString root = freshDir(QStringLiteral("readd7"));
    const QString dir = root + QStringLiteral("/dl");
    const QByteArray torrent = oneFileTorrent(dir, 77);
    const QString file = dir + QLatin1Char('/') + kName;
    Node a(root + QStringLiteral("/a"));
    {
        EnvFor swallow("MX_TEST_READD_SWALLOW", "deleted");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs));
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, true);
        QCOMPARE(a.be->addTorrent({}, torrent, dir, true, {}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->readdSwallowedForTests() == 1; }, kWaitMs), "the deleted alert never came");
    QVERIFY(settled(a));
    QCOMPARE(a.added.count(id), 1);
    QVERIFY2(a.removed.isEmpty(), "told before libtorrent had let it go");
    QVERIFY2(lookUntil(a, [&] { return a.removed.size() == 1; }), "the add since waits for a lost alert for ever");
    QVERIFY(QTest::qWaitFor([&] { return a.added.count(id) == 2; }, kWaitMs));
    QVERIFY(settled(a));
    QVERIFY2(!QFileInfo::exists(file), "the file of the removed torrent was not deleted");
    QCOMPARE(a.snap(id).have.count(true), 0);
    QVERIFY(!a.snap(id).finished);
    QCOMPARE(a.removed.size(), 1);
#endif
}

// [readd-617] round 2, F2: the removal waits for a rename whose file_renamed_alert is lost; the add since waits behind
// it. The watchdog (made short here, MX_TEST_READD_WATCH_MS) finds the file renamed in libtorrent's own names: the rename
// ends, the removal runs and the add since goes on
void TstBtReadd::renameAlertLostReaddGoesOn()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_SWALLOW, MX_TEST_READD_WATCH_MS)");
#else
    const QString root = freshDir(QStringLiteral("readd8"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    const QByteArray torrent = oneFileTorrent(first, 78);
    const QString renamed = QStringLiteral("Sample Show - Episode 10.bin");
    Node a(root + QStringLiteral("/a"));
    {
        EnvFor swallow("MX_TEST_READD_SWALLOW", "renamed");
        EnvFor watch("MX_TEST_READD_WATCH_MS", "300");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        QVERIFY2(a.be->renameTorrentFiles(id, {{0, renamed}}, &err), qPrintable(err));
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.size() == 1; }, kWaitMs), "the removal waits for a lost alert for ever");
    QVERIFY2(QTest::qWaitFor([&] { return a.added.count(id) == 2; }, kWaitMs), "the add since never reached libtorrent");
    QVERIFY(settled(a));
    QCOMPARE(btOf(a)->readdSwallowedForTests(), 1);
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY2(QFileInfo::exists(first + QLatin1Char('/') + renamed), "the rename the removed one ran did not end");
    QCOMPARE(a.removed.size(), 1);
#endif
}


// [readd-617] round 2, F4: commands for the add since, given while it waits behind the removal of the one before (a
// rename): they are its own and are answered (on 6.16 and in round 1 the add before answered them, and the answer was
// dropped as one of an earlier add: whoever asked waited for ever)
void TstBtReadd::commandsForReaddWaitingBehindRename()
{
    const QString root = freshDir(QStringLiteral("readd10"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second"),
                  third = root + QStringLiteral("/third");
    QDir().mkpath(second);
    QDir().mkpath(third);
    const QByteArray torrent = oneFileTorrent(first, 80);
    const QString renamed = QStringLiteral("Sample Show - Episode 12.bin");
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    int trackerLists = 0;
    QStringList moved;
    connect(a.ev, &TorrentEvents::torrentTrackers, this, [&](const QString &i, const mx::TorrentTrackers &) { if (i == id) ++trackerLists; });
    connect(a.ev, &TorrentEvents::torrentStorageMoved, this, [&](const QString &i, const QString &path, bool ok, const QString &e) {
        if (i == id) moved << (ok ? QDir::cleanPath(path) : QStringLiteral("failed: ") + e);
    });
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        QVERIFY2(a.be->renameTorrentFiles(id, {{0, renamed}}, &err), qPrintable(err));
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        QVERIFY(a.be->requestTrackers(id));
        QVERIFY(a.be->moveStorage(id, third));
    }
    QVERIFY2(QTest::qWaitFor([&] { return trackerLists == 1; }, kWaitMs), "the tracker list of the add since never came");
    QVERIFY2(QTest::qWaitFor([&] { return !moved.isEmpty(); }, kWaitMs), "the move of the add since was never answered");
    QVERIFY(settled(a));
    QCOMPARE(moved, QStringList{QDir::cleanPath(third)});
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(third));
    QCOMPARE(a.removed.size(), 1);
    QCOMPARE(a.added.count(id), 2);
    QCOMPARE(trackerLists, 1);
    QVERIFY2(QFileInfo::exists(first + QLatin1Char('/') + renamed), "the rename the removed one ran did not end");
}

// [readd-617] round 2, F6: the removed add becomes finished by a change of its wanted files right before its removal (told
// by Worker::checkFinished at once, or at the state update that the worker is made to take before the removal); that
// "finished" reaches the main thread after the id was added again (to an empty folder). It is not the new add's
void TstBtReadd::finishedOfRemovedOneNotTakenForReadd()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (BtPlugin::stateUpdateNowForTests)");
#else
    const QString root = freshDir(QStringLiteral("readd11"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    const QString pack = first + QStringLiteral("/Sample Show");
    QDir().mkpath(second);
    makeFile(pack + QStringLiteral("/Sample Show - Episode 1.bin"), 1024 * 1024, 87);   // 16 whole pieces
    makeFile(pack + QStringLiteral("/Sample Show - Episode 2.bin"), 1024 * 1024 + 99, 88);
    const QByteArray torrent = makeTorrent(pack, 64 * 1024);
    QVERIFY(QFile::remove(pack + QStringLiteral("/Sample Show - Episode 2.bin")));   // the second file is missing
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);   // runs: its files are checked (no peer has the second)
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).hasMetadata && a.snap(id).have.count(true) == 16 && a.snap(id).state != TransferState::Verifying; }, kWaitMs));
    QVERIFY(settled(a));
    QVERIFY(!a.snap(id).finished);
    QVERIFY(!a.finished.contains(id));
    const int episode1 = a.snap(id).files.at(0).path.endsWith(QLatin1String("Episode 1.bin")) ? 0 : 1;
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->setWantedFiles(id, {episode1});   // finished now (Worker::checkFinished)
        btOf(a)->stateUpdateNowForTests(id);      // told before the removal is taken (at once, or at a state update)
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
    }
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 1 && a.added.count(id) == 2; }, kWaitMs));
    QVERIFY(settled(a));
    QVERIFY2(!a.finished.contains(id), "the removed one's \"finished\" was taken for the add since");
    QVERIFY(!a.snap(id).finished);
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(second));
#endif
}

// [readd-617] round 2, F6: a status report of the removed add (libtorrent's state update, taken by the worker right
// before the removal) reaches the main thread after the id was added again (to an empty folder): it is not the new add's
void TstBtReadd::snapshotOfRemovedOneNotTakenForReadd()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (BtPlugin::stateUpdateNowForTests)");
#else
    const QString root = freshDir(QStringLiteral("readd12"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    const QByteArray torrent = oneFileTorrent(first, 89);
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    std::unique_ptr<HeldWorker> hold2;
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->pauseTorrent(id);                // its status changes: in the next state update
        btOf(a)->stateUpdateNowForTests();     // reported (finished, in "first") before the removal is taken
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        QVERIFY(!a.snap(id).finished);
        hold2 = std::make_unique<HeldWorker>(btOf(a));   // nothing of the new add is reported before the check below
    }
    QVERIFY(hold2->wait());   // the worker has done the four: its report of the state update is in this thread's queue
    QCoreApplication::sendPostedEvents();
    QVERIFY2(!a.snap(id).finished, "the removed one's status was taken for the add since");
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(second));
    hold2->release();
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 1 && a.added.count(id) == 2; }, kWaitMs));
    QVERIFY(settled(a));
    QVERIFY(!a.snap(id).finished);
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(second));
#endif
}

// [rev-readd-617 r2] F4: commands for the add since (a move), given while it waits behind the removal of the one before (a
// rename), then that add is removed too. Its commands go with it: the move never reaches the one before (whose files
// would go to the third folder), and both removals are told
void TstBtReadd::revCommandsForCancelledReaddNeverReachTheOneBefore()
{
    const QString root = freshDir(QStringLiteral("rreadd7"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second"),
                  third = root + QStringLiteral("/third");
    QDir().mkpath(second);
    QDir().mkpath(third);
    const QByteArray torrent = oneFileTorrent(first, 91);
    const QString renamed = QStringLiteral("Sample Show - Episode 21.bin");
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    QStringList moved;
    connect(a.ev, &TorrentEvents::torrentStorageMoved, this, [&](const QString &i, const QString &path, bool ok, const QString &e) {
        if (i == id) moved << (ok ? QDir::cleanPath(path) : QStringLiteral("failed: ") + e);
    });
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        QVERIFY2(a.be->renameTorrentFiles(id, {{0, renamed}}, &err), qPrintable(err));
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        a.be->moveStorage(id, third);
        a.be->removeTorrent(id, false);
    }
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.size() == 2; }, kWaitMs), qPrintable(QString::number(a.removed.size())));
    QVERIFY(settled(a));
    QTest::qWait(300);
    QVERIFY(settled(a));
    QVERIFY(!a.be->torrents().contains(id));
    QVERIFY2(QDir(third).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).isEmpty(),
             "the move given to the add since moved the files of the one before");
    QVERIFY2(QFileInfo::exists(first + QLatin1Char('/') + renamed), "the file of the one before is not where its rename put it");
    QCOMPARE(a.removed.size(), 2);
    QCOMPARE(a.added.count(id), 1);
}

// [rev-readd-617 r2] F4: a pause given to the add before, right before its removal (a rename makes the removal wait) and
// the add of the id again, unpaused. The pause was the one before's: the add since runs (it is complete in its folder)
void TstBtReadd::revPauseOfTheOneBeforeNotTakenByReadd()
{
    const QString root = freshDir(QStringLiteral("rreadd8"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    const QByteArray torrent = oneFileTorrent(first, 92);
    QDir().mkpath(second);
    QVERIFY(QFile::copy(first + QLatin1Char('/') + kName, second + QLatin1Char('/') + kName));   // complete there too
    const QString renamed = QStringLiteral("Sample Show - Episode 22.bin");
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        QVERIFY2(a.be->renameTorrentFiles(id, {{0, renamed}}, &err), qPrintable(err));
        a.be->pauseTorrent(id);
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, second, false, {}, &err), id);
    }
    QVERIFY(QTest::qWaitFor([&] { return a.removed.size() == 1 && a.added.count(id) == 2; }, kWaitMs));
    QVERIFY2(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs), "the add since is not complete in its folder");
    QVERIFY(settled(a));
    QTest::qWait(500);
    QVERIFY(settled(a));
    QCOMPARE(QDir::cleanPath(a.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY2(!a.snap(id).paused, "the pause of the one before was taken by the add since");
    QVERIFY2(a.snap(id).state != TransferState::Paused, qPrintable(QString::number(int(a.snap(id).state))));
}

// [readd-617] round 3, C1: the watchdog lets the add before go while libtorrent still has its removed alert (held back
// here, as a disk that hangs would), the add since goes to libtorrent and is removed WITH its files before its add alert
// came. The late removed alert (of the handle of the add before) is not the add since's: it is removed with its files
// when its add alert comes, and told then (before, the alert took it: told early, and its add alert then found no torrent
// and removed it without its files: they stayed)
void TstBtReadd::removedAlertOfEarlierAddNotTakenByAddInFlight()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_HOLD)");
#else
    const QString root = freshDir(QStringLiteral("readd13"));
    const QString dir = root + QStringLiteral("/dl");
    const QByteArray torrent = oneFileTorrent(dir, 83);
    Node a(root + QStringLiteral("/a"));
    {
        EnvFor hold("MX_TEST_READD_HOLD", "removed");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs));
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, dir, true, {}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->heldForTests() == 1; }, kWaitMs), "the removed alert never came");
    // [readd-617] r4: the watchdog lets the one before go only once libtorrent has (its handle is gone)
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->frontGoneForTests(id); }, kWaitMs), "libtorrent kept the torrent");
    QVERIFY(settled(a));
    QVERIFY(a.removed.isEmpty());
    QCOMPARE(a.added.count(id), 1);   // the add since waits for the one before
    {
        HeldWorker hold(btOf(a));   // the three run one after the other: the add alert of the add since comes after them
        QVERIFY(hold.wait());
        btOf(a)->lookAsAtWatchTimeForTests();   // the one before goes: the add since goes to libtorrent
        a.be->removeTorrent(id, true);          // removed with its files while its add is on its way
        btOf(a)->replayHeldForTests();          // the removed alert of the one before comes now
    }
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.size() == 2; }, kWaitMs), qPrintable(QString::number(a.removed.size())));
    QVERIFY(settled(a));
    QVERIFY(!a.be->torrents().contains(id));
    QVERIFY2(!QFileInfo::exists(dir + QLatin1Char('/') + kName), "the files of the add removed with its files stayed");
#endif
}

// [readd-617] round 3, N5: removed WITH its files and added again at once; the delete hangs (its alert is held back) past
// the watchdog's time. The add since waits as long as the files are deleted, and goes on when the delete ends
void TstBtReadd::readdWaitsPastWatchTimeWhileFilesAreDeleted()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_HOLD)");
#else
    const QString root = freshDir(QStringLiteral("readd14"));
    const QString dir = root + QStringLiteral("/dl");
    const QByteArray torrent = oneFileTorrent(dir, 84);
    Node a(root + QStringLiteral("/a"));
    {
        EnvFor hold("MX_TEST_READD_HOLD", "deleted");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs));
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, true);
        QCOMPARE(a.be->addTorrent({}, torrent, dir, true, {}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->heldForTests() == 1; }, kWaitMs), "the deleted alert never came");
    QVERIFY(settled(a));
    btOf(a)->lookAsAtWatchTimeForTests();
    QVERIFY(settled(a));
    QVERIFY(a.removed.isEmpty());
    QVERIFY2(a.added.count(id) == 1, "the add since went to libtorrent while the files of the one before were deleted");
    btOf(a)->replayHeldForTests();
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.size() == 1 && a.added.count(id) == 2; }, kWaitMs), "the add since never went on");
    QVERIFY(settled(a));
    QVERIFY(a.be->torrents().contains(id));
#endif
}


// [readd-617] round 3, N2: OctoMX ends while the add before downloads (libtorrent has written a file of it: its writes are
// watched, MX_TEST_READD_END_UNSETTLED makes the end look at them), and its removal and the add of the id again wait for
// a rename of it (round 4: one that never ends). The look at the end after the session leaves the record of the add
// before with its removal written down; the next start ends the rename, removes it, and the add comes again
void TstBtReadd::quitWhileOneBeforeDownloadsKeepsReaddRecord()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_END_UNSETTLED)");
#else
    const QString root = freshDir(QStringLiteral("readd16"));
    const QString src = root + QStringLiteral("/src"), dl = root + QStringLiteral("/dl"), second = root + QStringLiteral("/second");
    QDir().mkpath(dl);
    QDir().mkpath(second);
    const QByteArray torrent = oneFileTorrent(src, 87);
    const QString renamed = QStringLiteral("Sample Show - Episode 23.bin");
    QString id;
    {
        Node a(root + QStringLiteral("/a"));
        {
            EnvFor stall("MX_TEST_READD_STALL_RENAME_AFTER", "0");
            EnvFor end("MX_TEST_READD_END_UNSETTLED", "1");
            a.create();
        }
        QVERIFY(a.start());
        QString err;
        id = a.be->addTorrent({}, torrent, dl, false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return a.added.contains(id); }, kWaitMs));
        a.be->injectPiece(id, 0, readRange(src + QLatin1Char('/') + kName, 0, 64 * 1024));
        QVERIFY2(QTest::qWaitFor([&] { return a.done.value(id).contains(0); }, kWaitMs), "the piece was never written");
        QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->watchedForTests(id) > 0; }, kWaitMs), "the file written is not watched");
        {
            HeldWorker hold(btOf(a));
            QVERIFY(hold.wait());
            QVERIFY2(a.be->renameTorrentFiles(id, {{0, renamed}}, &err), qPrintable(err));
            a.be->removeTorrent(id, false);
            QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        }
        QVERIFY(settled(a));
        QVERIFY(a.removed.isEmpty());
        a.destroy();
    }
    QFile rf(root + QStringLiteral("/a/bt/torrents/") + id + QStringLiteral(".json"));
    QVERIFY(rf.open(QIODevice::ReadOnly));
    const QJsonObject rec = QJsonDocument::fromJson(rf.readAll()).object();
    rf.close();
    QVERIFY2(rec.value(QStringLiteral("afterRename")).toInt() & 1, "the record of the add before does not say it is being removed");
    QCOMPARE(QDir::cleanPath(rec.value(QStringLiteral("savePath")).toString()), QDir::cleanPath(dl));
    Node b(root + QStringLiteral("/a"));
    {
        EnvFor hold("MX_TEST_READD_HOLD", "removed");   // the one before stays until the row has looked
        b.create();
    }
    QVERIFY(b.start());
    QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->knownForTests(id); }, kWaitMs), "the record was not restored");
    QVERIFY(settled(b));
    QVERIFY(!btOf(b)->shownForTests(id));   // the one before, leaving: told to nobody
    QVERIFY(!b.be->torrents().contains(id));
    QString err;
    QCOMPARE(b.be->addTorrent({}, torrent, second, true, {}, &err), id);   // as the engine's row
    QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->heldForTests() == 1; }, kWaitMs), "the one before never left");
    btOf(b)->replayHeldForTests();
    QVERIFY2(QTest::qWaitFor([&] { return b.added.contains(id); }, kWaitMs), "no torrent of the id at the next start");
    QVERIFY(settled(b));
    QVERIFY2(b.be->torrents().contains(id), "the add that waited at the quit was lost");
    QCOMPARE(QDir::cleanPath(b.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY2(QFileInfo::exists(dl + QLatin1Char('/') + renamed), "the rename of the add before did not end at the next start");
#endif
}

// [readd-617] round 3: a torrent being removed whose torrent libtorrent has destroyed (its removed alert held back, so the
// worker still has it): every command the facade has for it, and the settings that reach every torrent, change nothing
// and end nothing (before, the tracker list asked of its handle threw, and the exception ended the program). Round 4:
// once as the facade sends them, then each again with the check that the torrent is being removed out of the way: each
// reaches the handle that is gone, and libtorrent's error is caught (no other exception is)
void TstBtReadd::commandsForRemovedOneWhoseTorrentIsGone()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_HOLD)");
#else
    const QString root = freshDir(QStringLiteral("readd17"));
    const QString dir = root + QStringLiteral("/dl");
    const QByteArray torrent = oneFileTorrent(dir, 88);
    Node a(root + QStringLiteral("/a"));
    {
        EnvFor hold("MX_TEST_READD_HOLD", "removed");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs));
    QVERIFY(settled(a));
    a.be->removeTorrent(id, false);
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->heldForTests() == 1; }, kWaitMs), "the removed alert never came");
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->handleGoneForTests(id); }, kWaitMs), "libtorrent kept the torrent");
    btOf(a)->commandsForTests(id);
    QVERIFY(settled(a));
    QVERIFY(a.removed.isEmpty());
    QVERIFY(!QFileInfo::exists(root + QStringLiteral("/a/bt/torrents/") + id + QStringLiteral(".json")));
    btOf(a)->commandsForTests(id, true);
    QVERIFY(settled(a));
    QVERIFY(a.removed.isEmpty());
    btOf(a)->replayHeldForTests();
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.size() == 1; }, kWaitMs), "the removal was never told");
    QVERIFY(settled(a));
    QVERIFY(!a.be->torrents().contains(id));
    QVERIFY(QFileInfo::exists(dir + QLatin1Char('/') + kName));
    QVERIFY(!QFileInfo::exists(root + QStringLiteral("/a/bt/nowhere")));
#endif
}

// [readd-617] round 3, C2: OctoMX ends while the add before drops an unwanted file (the drop is in its step out of
// libtorrent: the removed alert of that step is held back), and its removal and the add of the id again wait for the drop.
// Round 4: the end leaves the record of the add before with the drop and its removal written down (and the drop's note
// of the edge pieces, .dropedges, that belongs to it); the next start takes the drop up, removes it, and the add comes
// again: nothing of the drop of the one before stays in the folder of the torrents
void TstBtReadd::quitWhileDropWaitsLeavesNothingOfTheOneBefore()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_HOLD)");
#else
    const QString root = freshDir(QStringLiteral("readd18"));
    const QString src = root + QStringLiteral("/src"), dl = root + QStringLiteral("/dl"), second = root + QStringLiteral("/second");
    QDir().mkpath(dl);
    QDir().mkpath(second);
    const QString top = src + QStringLiteral("/Sample Show/");
    constexpr int kPiece = 64 * 1024;
    // as tst_bt_drop.cpp: no edge of a file on the edge of a piece
    makeFile(top + QStringLiteral("a.bin"), 3 * kPiece + 5000, 94);
    makeFile(top + QStringLiteral("b.bin"), 9 * kPiece + 777, 95);
    makeFile(top + QStringLiteral("c.bin"), 5 * kPiece + 31, 96);
    const QByteArray torrent = makeTorrent(src + QStringLiteral("/Sample Show"), kPiece);
    QByteArray all;
    for (const char *f : {"a.bin", "b.bin", "c.bin"}) {
        QFile x(top + QLatin1String(f));
        QVERIFY(x.open(QIODevice::ReadOnly));
        all += x.readAll();
    }
    const int lastOfB = int((3 * kPiece + 5000 + 9 * kPiece + 777 - 1) / kPiece);
    const QString profile = root + QStringLiteral("/a");
    const QString sidecar = profile + QStringLiteral("/bt/torrents/%1.dropedges");
    QString id;
    {
        Node a(profile);
        {
            EnvFor hold("MX_TEST_READD_HOLD", "removed");
            a.create();
        }
        QVERIFY(a.start());
        QString err;
        id = a.be->addTorrent({}, torrent, dl, false, {0, 1}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return a.added.contains(id); }, kWaitMs));
        for (int p = 0; p <= lastOfB; ++p)
            a.be->injectPiece(id, p, all.mid(qsizetype(p) * kPiece, kPiece));
        QVERIFY2(QTest::qWaitFor([&] { return a.done.value(id).size() == lastOfB + 1; }, kWaitMs), "the pieces were never written");
        QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->watchedForTests(id) >= 2; }, kWaitMs), "a and b have no origin");
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
        a.be->setWantedFiles(id, {0, 2});
        QVERIFY(QTest::qWaitFor([&] { return !a.snap(id).finished; }, kWaitMs));
        QVERIFY(settled(a));
        a.be->dropFiles(id, {1});
        QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->heldForTests() == 1; }, kWaitMs), "the drop never took the torrent out");
        QVERIFY2(QFileInfo::exists(sidecar.arg(id)), "the drop has no note of its edge pieces");
        {
            HeldWorker hold(btOf(a));
            QVERIFY(hold.wait());
            a.be->removeTorrent(id, false);
            QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        }
        QVERIFY(settled(a));
        QVERIFY(a.removed.isEmpty());
        a.destroy();
    }
    QVERIFY2(QFileInfo::exists(sidecar.arg(id)), "the note of the drop went at the quit");
    Node b(profile);
    {
        EnvFor hold("MX_TEST_READD_HOLD", "removed");   // the one before stays until the row has looked
        b.create();
    }
    QVERIFY(b.start());
    QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->knownForTests(id); }, kWaitMs), "the record was not restored");
    QVERIFY(settled(b));
    QVERIFY(!btOf(b)->shownForTests(id));   // the one before, leaving: told to nobody
    QVERIFY(!b.be->torrents().contains(id));
    QString err;
    QCOMPARE(b.be->addTorrent({}, torrent, second, true, {}, &err), id);   // as the engine's row
    QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->heldForTests() == 1; }, kWaitMs), "the one before never left");
    btOf(b)->replayHeldForTests();
    QVERIFY2(QTest::qWaitFor([&] { return b.added.contains(id); }, kWaitMs), "no torrent of the id at the next start");
    QVERIFY(settled(b));
    QVERIFY2(b.be->torrents().contains(id), "the add that waited at the quit was lost");
    QCOMPARE(QDir::cleanPath(b.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY2(!QFileInfo::exists(sidecar.arg(id)), "the note of the drop of the one before stayed");
    QVERIFY(QFileInfo::exists(dl + QStringLiteral("/Sample Show/a.bin")));
#endif
}

// [rev-readd-617 r3] a rename of the add before is cut at the quit (it stops after the first file: Episode 7 is under its
// new name), and the user has made a file of his own under the old name meanwhile. The undo at the quit never moves the
// torrent's file over it: the user's file stays as it is, the torrent's file stays under the new name (nothing is lost)
void TstBtReadd::revQuitUndoNeverOverwritesAFileOfTheUser()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_STALL_RENAME_AFTER)");
#else
    const QString root = freshDir(QStringLiteral("rreadd9"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    const QString top = QStringLiteral("Sample Show");
    const QString e7 = top + QStringLiteral("/Sample Show - Episode 7.bin"), e8 = top + QStringLiteral("/Sample Show - Episode 8.bin");
    const QString e21 = top + QStringLiteral("/Sample Show - Episode 21.bin"), e22 = top + QStringLiteral("/Sample Show - Episode 22.bin");
    makeFile(first + QLatin1Char('/') + e7, 300 * 1024 + 11, 97);
    makeFile(first + QLatin1Char('/') + e8, 200 * 1024 + 7, 98);
    const QByteArray torrent = makeTorrent(first + QLatin1Char('/') + top, 64 * 1024);
    const QByteArray torrentData = sha1File(first + QLatin1Char('/') + e7);
    auto at = [&](const QString &rel) { return QFileInfo::exists(first + QLatin1Char('/') + rel); };
    const QByteArray mine("the user's own file, made while the rename stood still");
    {
        Node a(root + QStringLiteral("/a"));
        {
            EnvFor stall("MX_TEST_READD_STALL_RENAME_AFTER", "1");
            a.create();
        }
        QVERIFY(a.start());
        QString err;
        const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
        QVERIFY(settled(a));
        {
            HeldWorker hold(btOf(a));
            QVERIFY(hold.wait());
            QVERIFY2(a.be->renameTorrentFiles(id, {{0, e21}, {1, e22}}, &err), qPrintable(err));
            a.be->removeTorrent(id, false);
            QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        }
        QVERIFY2(QTest::qWaitFor([&] { return at(e21) && !at(e7); }, kWaitMs), "the first file was never renamed");
        QVERIFY(settled(a));
        QFile f(first + QLatin1Char('/') + e7);
        QVERIFY(f.open(QIODevice::NewOnly | QIODevice::WriteOnly));
        QCOMPARE(f.write(mine), qint64(mine.size()));
        f.close();
        a.destroy();
    }
    QFile f(first + QLatin1Char('/') + e7);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY2(f.readAll() == mine, "the undo at the quit wrote over a file of the user");
    QVERIFY2(at(e21), "the torrent's file under its new name went");
    QCOMPARE(sha1File(first + QLatin1Char('/') + e21), torrentData);
    QVERIFY(at(e8));
#endif
}

// [rev-readd-617 r3] the rename of the add before would move Episode 8 into a folder the user had made and left empty
// ("Keep"); it is cut at the quit after the first file (Episode 8 never moved). The undo at the quit takes away only
// folders the rename emptied: the user's empty folder, which the rename never put a file into, stays.
// [readd-617] round 4: nothing is undone at the quit any more (the files stay as the cut rename left them, the next
// start finishes it): the folder check stays, the files are expected where the rename left them
void TstBtReadd::revQuitUndoKeepsAnEmptyFolderOfTheUser()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_STALL_RENAME_AFTER)");
#else
    const QString root = freshDir(QStringLiteral("rreadd10"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    const QString top = QStringLiteral("Sample Show");
    const QString e7 = top + QStringLiteral("/Sample Show - Episode 7.bin"), e8 = top + QStringLiteral("/Sample Show - Episode 8.bin");
    const QString e21 = top + QStringLiteral("/Sample Show - Episode 21.bin");
    const QString keep = top + QStringLiteral("/Keep"), e22 = keep + QStringLiteral("/Sample Show - Episode 22.bin");
    makeFile(first + QLatin1Char('/') + e7, 300 * 1024 + 11, 99);
    makeFile(first + QLatin1Char('/') + e8, 200 * 1024 + 7, 100);
    const QByteArray torrent = makeTorrent(first + QLatin1Char('/') + top, 64 * 1024);
    QVERIFY(QDir().mkpath(first + QLatin1Char('/') + keep));   // the user's, empty, made after the .torrent
    auto at = [&](const QString &rel) { return QFileInfo::exists(first + QLatin1Char('/') + rel); };
    {
        Node a(root + QStringLiteral("/a"));
        {
            EnvFor stall("MX_TEST_READD_STALL_RENAME_AFTER", "1");
            a.create();
        }
        QVERIFY(a.start());
        QString err;
        const QString id = a.be->addTorrent({}, torrent, first, false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
        QVERIFY(settled(a));
        {
            HeldWorker hold(btOf(a));
            QVERIFY(hold.wait());
            QVERIFY2(a.be->renameTorrentFiles(id, {{0, e21}, {1, e22}}, &err), qPrintable(err));
            a.be->removeTorrent(id, false);
            QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        }
        QVERIFY2(QTest::qWaitFor([&] { return at(e21); }, kWaitMs), "the first file was never renamed");
        QVERIFY(settled(a));
        QVERIFY(at(keep) && at(e8));
        a.destroy();
    }
    QVERIFY(at(e21) && at(e8) && !at(e7));
    QVERIFY2(QFileInfo(first + QLatin1Char('/') + keep).isDir(), "the quit took away an empty folder of the user");
#endif
}


// [readd-617] round 4: the next start of a profile whose re-add waited when OctoMX ended (or crashed). The add before is
// restored told to nobody when its removal is written down (hidden), finishes its step and leaves; the add comes again
// from where it was asked (here as the engine's row adds it at the start: the backend does not have it). When `same`, the
// add asks for the old names in the same folder (the engine heard of no rename): it takes the files under the new names,
// downloads nothing, and the engine is told the names (torrentRenamed)
void TstBtReadd::nextStartAddsAgain(const Show &s, const QString &to, bool hidden)
{
    const bool same = QDir::cleanPath(to) == QDir::cleanPath(s.first);
    Node b(s.profile);
    {
        // the one before cannot leave before the row has looked (its removed alert held until the add since is asked)
        EnvFor hold("MX_TEST_READD_HOLD", hidden ? "removed" : "");
        b.create();
    }
    QStringList renamed;
    QObject::connect(b.ev, &mx::TorrentEvents::torrentRenamed, b.ev, [&renamed](const QString &id, bool ok, const QString &) {
        if (ok)
            renamed << id;
    });
    QVERIFY(b.start());
    QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->knownForTests(s.id); }, kWaitMs), "the record was not restored");
    QVERIFY(settled(b));
    QCOMPARE(btOf(b)->shownForTests(s.id), !hidden);
    QCOMPARE(b.be->torrents().contains(s.id), !hidden);
    QString err;
    QCOMPARE(b.be->addTorrent({}, s.torrent, to, false, {}, &err), s.id);   // as the engine's row (its torrent is not there)
    if (hidden) {
        QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->heldForTests() == 1; }, kWaitMs), "the one before never left");
        btOf(b)->replayHeldForTests();
    }
    QVERIFY2(QTest::qWaitFor([&] { return b.added.contains(s.id); }, kWaitMs), "the add never came");
    QVERIFY(settled(b));
    QVERIFY(b.be->torrents().contains(s.id));
    QCOMPARE(QDir::cleanPath(b.snap(s.id).savePath), QDir::cleanPath(to));
    QVERIFY2(s.at(s.e21) && s.at(s.e22), "the rename of the one before did not end");
    QVERIFY2(!s.at(s.e7) && !s.at(s.e8), "a file stayed under its old name");
    if (same) {
        QVERIFY2(QTest::qWaitFor([&] { return b.snap(s.id).finished; }, kWaitMs), "the add did not take the files under the new names");
        const mx::TorrentSnapshot sn = b.snap(s.id);
        QCOMPARE(sn.files.size(), 2);
        QCOMPARE(QDir::fromNativeSeparators(sn.files.at(0).path), s.e21);
        QCOMPARE(QDir::fromNativeSeparators(sn.files.at(1).path), s.e22);
        QVERIFY2(QTest::qWaitFor([&] { return renamed.contains(s.id); }, kWaitMs), "the names were never told");
        QVERIFY2(engineTakesNames(b, s.id), "the snapshot never said the names are untold");   // r6: as the engine's row
        QVERIFY2(QTest::qWaitFor([&] { return !s.record().value(QStringLiteral("namesUntold")).toBool(); }, kWaitMs), "the record still says the names are untold");
    }
    QVERIFY2(s.leftOver().isEmpty(), qPrintable(QStringLiteral("left in the folder of the torrents: ") + s.leftOver().join(QLatin1Char(' '))));
    QVERIFY(!s.removalWritten());
    QCOMPARE(s.recordSavePath(), QDir::cleanPath(to));
}

// [readd-617] round 4, the kill points of a re-add that waits behind a rename of the add before (a child process ends
// at each, then the next start). The re-add's follow-up is the engine's row (written before it asks the backend, see
// the report); the backend has at every moment the record of the add before with its removal written down (the next
// start ends the step and removes it), or the re-add's record, never neither
void TstBtReadd::killPoints_data()
{
    QTest::addColumn<QByteArray>("seam");
    QTest::addColumn<QByteArray>("value");
    QTest::addColumn<bool>("quit");
    QTest::addColumn<bool>("same");
    QTest::addColumn<bool>("oldRecord");
    for (bool same : {false, true}) {
        const char *f = same ? " same folder" : " other folder";
        QTest::newRow((QByteArray("K1 in the rename") + f).constData()) << QByteArray("MX_TEST_RENAME_CRASH_AFTER") << QByteArray("1") << false << same << true;
        QTest::newRow((QByteArray("K2 at the end") + f).constData()) << QByteArray("MX_TEST_READD_CRASH_AT") << QByteArray("1") << true << same << true;
        QTest::newRow((QByteArray("K3 rename ended") + f).constData()) << QByteArray("MX_TEST_RENAME_CRASH_AT_END") << QByteArray("1") << false << same << true;
        QTest::newRow((QByteArray("K4 removal began") + f).constData()) << QByteArray("MX_TEST_READD_CRASH_AT") << QByteArray("2") << false << same << true;
        QTest::newRow((QByteArray("K5 add written") + f).constData()) << QByteArray("MX_TEST_READD_CRASH_AT") << QByteArray("3") << false << same << false;
    }
}

void TstBtReadd::killPoints()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_CRASH_AT)");
#else
    QFETCH(QByteArray, seam);
    QFETCH(QByteArray, value);
    QFETCH(bool, quit);
    QFETCH(bool, same);
    QFETCH(bool, oldRecord);
    const Show s(QStringLiteral("readd19"), 101);
    const QString to = same ? s.first : s.second;
    QList<QPair<QByteArray, QByteArray>> env{{seam, value}};
    if (quit)
        env.append({QByteArray("MX_TEST_READD_STALL_RENAME_AFTER"), QByteArray("1")});
    QVERIFY2(crashChild(s, to, quit, env), "the child did not end at the seam");
    QVERIFY2(!s.record().isEmpty(), "no record of the torrent");
    if (oldRecord) {
        QVERIFY2(s.removalWritten(), "the record of the add before does not say it is being removed");
        QCOMPARE(s.recordSavePath(), QDir::cleanPath(s.first));
    } else {
        QVERIFY(!s.removalWritten());
        QCOMPARE(s.recordSavePath(), QDir::cleanPath(to));
    }
    if (seam == "MX_TEST_RENAME_CRASH_AFTER" || quit)
        QVERIFY(s.at(s.e21) && s.at(s.e8));   // cut in the middle: the next start ends it
    nextStartAddsAgain(s, to, oldRecord);
#endif
}

// [readd-617] round 4, item 8 (a): the rename the re-add waits for ends in the end's wait (its alert is lost: found by
// libtorrent's names; MX_TEST_READD_END_WAIT_MS: as long as it takes): the re-add's record is what the next start has
void TstBtReadd::quitWhileReaddWaitsBehindRename()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_SWALLOW)");
#else
    const QString root = freshDir(QStringLiteral("readd9"));
    const QString first = root + QStringLiteral("/first"), second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    const QByteArray torrent = oneFileTorrent(first, 79);
    const QString renamed = QStringLiteral("Sample Show - Episode 11.bin");
    QString id;
    {
        Node a(root + QStringLiteral("/a"));
        {
            EnvFor swallow("MX_TEST_READD_SWALLOW", "renamed");
            EnvFor wait("MX_TEST_READD_END_WAIT_MS", QByteArray::number(kWaitMs));
            a.create();
        }
        QVERIFY(a.start());
        QString err;
        id = a.be->addTorrent({}, torrent, first, false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
        QVERIFY(settled(a));
        {
            HeldWorker hold(btOf(a));
            QVERIFY(hold.wait());
            QVERIFY2(a.be->renameTorrentFiles(id, {{0, renamed}}, &err), qPrintable(err));
            a.be->removeTorrent(id, false);
            QCOMPARE(a.be->addTorrent({}, torrent, second, true, {}, &err), id);
        }
        QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->readdSwallowedForTests() == 1; }, kWaitMs), "the rename never came");
        QVERIFY(settled(a));
        QVERIFY(a.removed.isEmpty());
        a.destroy();
    }
    QVERIFY2(QFileInfo::exists(first + QLatin1Char('/') + renamed), "the rename of the one removed did not end at the quit");
    QVERIFY(!QFileInfo::exists(first + QLatin1Char('/') + kName));
    Node b(root + QStringLiteral("/a"));
    b.create();
    QVERIFY(b.start());
    QVERIFY2(QTest::qWaitFor([&] { return b.added.contains(id); }, kWaitMs), "no torrent of the id at the next start");
    QVERIFY(settled(b));
    QVERIFY2(b.be->torrents().contains(id), "the add that waited at the quit was lost");
    QCOMPARE(QDir::cleanPath(b.snap(id).savePath), QDir::cleanPath(second));
    QVERIFY(!b.snap(id).finished);
    QVERIFY(b.removed.isEmpty());
#endif
}

// [readd-617] round 4, item 8 (b): the rename the re-add waits for never ends (MX_TEST_READD_STALL_RENAME_AFTER=0) and the
// end does not wait (MX_TEST_READD_END_WAIT_MS=0): nothing moves at the end; the record of the add before stays with the
// rename's plan and its removal; the next start ends the rename, removes it, and the add comes again
void TstBtReadd::quitWhileReaddWaitsBehindRenameThatNeverEnds()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_STALL_RENAME_AFTER)");
#else
    Show s(QStringLiteral("readd20"), 103);
    {
        Node a(s.profile);
        {
            EnvFor stall("MX_TEST_READD_STALL_RENAME_AFTER", "0");
            EnvFor wait("MX_TEST_READD_END_WAIT_MS", "0");
            a.create();
        }
        QVERIFY(a.start());
        QVERIFY(renameRemoveReadd(a, s, s.second));
        QVERIFY(settled(a));
        QVERIFY(a.removed.isEmpty());
        QCOMPARE(a.added.count(s.id), 1);
        a.destroy();
    }
    QVERIFY2(s.at(s.e7) && s.at(s.e8) && !s.at(s.e21) && !s.at(s.e22), "a file moved at the end");
    QVERIFY(s.removalWritten());
    QCOMPARE(s.recordSavePath(), QDir::cleanPath(s.first));
    QVERIFY(s.record().contains(QStringLiteral("namesTo")));
    nextStartAddsAgain(s, s.second, true);
#endif
}

// [readd-617] round 4: OctoMX ends in the middle of a rename of the add before (it stops after the first file), whose
// removal and the add of the id again wait for it. Nothing moves at the end (libtorrent's session still runs: a job of it
// could move a file after us); a piece given to the add since while it waits is told failed at once (not kept). The
// next start finishes the rename forward and removes the add before; the add comes again, nothing of the one before stays
void TstBtReadd::quitInMiddleOfRenameLeavesNoNameNobodyTracks()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_STALL_RENAME_AFTER)");
#else
    Show s(QStringLiteral("readd15"), 85);
    {
        Node a(s.profile);
        {
            EnvFor stall("MX_TEST_READD_STALL_RENAME_AFTER", "1");
            a.create();
        }
        QVERIFY(a.start());
        QVERIFY(renameRemoveReadd(a, s, s.second));
        QVERIFY2(QTest::qWaitFor([&] { return s.at(s.e21); }, kWaitMs), "the first file was never renamed");
        QVERIFY(settled(a));
        QVERIFY(a.removed.isEmpty());
        QCOMPARE(a.added.count(s.id), 1);
        a.be->injectPiece(s.id, 0, QByteArray(64 * 1024, 'x'));
        QVERIFY2(QTest::qWaitFor([&] { return a.failed.value(s.id).contains(0); }, kWaitMs), "a piece for the waiting add was kept");
        a.destroy();
    }
    QVERIFY2(s.at(s.e21) && s.at(s.e8) && !s.at(s.e7) && !s.at(s.e22), "a file moved at the end");
    QVERIFY(s.removalWritten());
    nextStartAddsAgain(s, s.second, true);
    QVERIFY2(QDir(s.second).entryList({QStringLiteral(".*.names")}, QDir::Dirs | QDir::Hidden).isEmpty()
                 && QDir(s.first).entryList({QStringLiteral(".*.names")}, QDir::Dirs | QDir::Hidden).isEmpty(),
             "a names stage stayed");
#endif
}

// [readd-617] round 4, item 3: as above, and the add comes again in the same folder asking for the old names (the
// engine heard of no rename: its reports go to the add that ran it). It takes the files under the new names: nothing
// is downloaded again, nothing stays under the old names, the engine is told the names
void TstBtReadd::cutRenameAtQuitReaddTakesTheNewNames()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_STALL_RENAME_AFTER)");
#else
    Show s(QStringLiteral("readd21"), 105);
    {
        Node a(s.profile);
        {
            EnvFor stall("MX_TEST_READD_STALL_RENAME_AFTER", "1");
            a.create();
        }
        QVERIFY(a.start());
        QVERIFY(renameRemoveReadd(a, s, s.first));
        QVERIFY2(QTest::qWaitFor([&] { return s.at(s.e21); }, kWaitMs), "the first file was never renamed");
        QVERIFY(settled(a));
        a.destroy();
    }
    nextStartAddsAgain(s, s.first, true);
#endif
}

// [readd-617] round 4, item 5 (C-b): a rename fails at its second file (MX_TEST_READD_RENAME_FAIL_AT=1) and is undone.
// It made a folder for the first file ("New"), and would have moved the second into a folder the user had made and left
// empty ("Keep"). The undo takes away the folder it made, and only that: the user's empty folder stays
void TstBtReadd::renameUndoKeepsAnEmptyFolderOfTheUser()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_RENAME_FAIL_AT)");
#else
    Show s(QStringLiteral("readd22"), 107);
    const QString made = s.top + QStringLiteral("/New"), keep = s.top + QStringLiteral("/Keep");
    QVERIFY(QDir().mkpath(s.first + QLatin1Char('/') + keep));   // the user's, empty, made after the .torrent
    Node a(s.profile);
    {
        EnvFor fail("MX_TEST_READD_RENAME_FAIL_AT", "1");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    QCOMPARE(a.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);
    QVERIFY(QTest::qWaitFor([&] { return a.snap(s.id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    bool ended = false, ok = true;
    QObject::connect(a.ev, &mx::TorrentEvents::torrentRenamed, a.ev, [&](const QString &id, bool good, const QString &) {
        if (id == s.id) {
            ended = true;
            ok = good;
        }
    });
    QVERIFY2(a.be->renameTorrentFiles(s.id, {{0, made + QStringLiteral("/Sample Show - Episode 21.bin")}, {1, keep + QStringLiteral("/Sample Show - Episode 22.bin")}}, &err),
             qPrintable(err));
    QVERIFY2(QTest::qWaitFor([&] { return ended; }, kWaitMs), "the rename never ended");
    QVERIFY(!ok);
    QVERIFY(settled(a));
    QVERIFY(s.at(s.e7) && s.at(s.e8));
    QVERIFY2(!s.at(made), "the folder the rename made stayed");
    QVERIFY2(QFileInfo(s.first + QLatin1Char('/') + keep).isDir(), "the undo took away an empty folder of the user");
#endif
}

// [readd-617] round 4, item 4: removed without its files and added again at once; libtorrent keeps the torrent of the
// add before (MX_TEST_READD_KEEP: as a job of it that does not end, its handle stays valid) and its removed alert does
// not come (held). Past the watchdog's time the add since still waits: the part file of the id (.<id>.parts) is the
// same name for both, the add before could still write it. When libtorrent lets it go, the add goes on
void TstBtReadd::readdWaitsWhileTheOneBeforeIsStillInLibtorrent()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_KEEP)");
#else
    const QString root = freshDir(QStringLiteral("readd23"));
    const QString dir = root + QStringLiteral("/dl");
    const QByteArray torrent = oneFileTorrent(dir, 109);
    Node a(root + QStringLiteral("/a"));
    {
        EnvFor hold("MX_TEST_READD_HOLD", "removed");
        EnvFor keep("MX_TEST_READD_KEEP", "1");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs));
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, dir, true, {}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->heldForTests() == 1; }, kWaitMs), "the removed alert never came");
    QVERIFY(settled(a));
    btOf(a)->lookAsAtWatchTimeForTests();
    QVERIFY(settled(a));
    QVERIFY(!btOf(a)->frontGoneForTests(id));
    QVERIFY2(a.added.count(id) == 1 && a.removed.isEmpty(), "the add since went to libtorrent while the one before was still in it");
    btOf(a)->replayHeldForTests();   // libtorrent lets it go, and its removed alert comes
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.size() == 1 && a.added.count(id) == 2; }, kWaitMs), "the add since never went on");
    QVERIFY(settled(a));
    QVERIFY(a.be->torrents().contains(id));
#endif
}

// [readd-617] round 4, item 7 (M5): removed and added again; the removed alert of the add before is held, libtorrent let
// it go (its handle is gone), the add since went on and is removed in its turn (its own removed alert held too). The
// alert of the add before then comes: it names another handle, the add since is not taken as gone (only its own alert
// ends it)
void TstBtReadd::removedAlertOfEarlierAddNotTakenByRemovedAddSince()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_HOLD)");
#else
    const QString root = freshDir(QStringLiteral("readd24"));
    const QString dir = root + QStringLiteral("/dl");
    const QByteArray torrent = oneFileTorrent(dir, 111);
    Node a(root + QStringLiteral("/a"));
    {
        EnvFor hold("MX_TEST_READD_HOLD", "removed,removed");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, torrent, dir, false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.finished.contains(id); }, kWaitMs));
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, torrent, dir, true, {}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->heldForTests() == 1; }, kWaitMs), "the removed alert never came");
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->frontGoneForTests(id); }, kWaitMs), "libtorrent kept the torrent");
    btOf(a)->lookAsAtWatchTimeForTests();
    QVERIFY2(QTest::qWaitFor([&] { return a.added.count(id) == 2; }, kWaitMs), "the add since never went on");
    QVERIFY(settled(a));
    const int told = a.removed.size();
    a.be->removeTorrent(id, false);
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->heldForTests() == 2; }, kWaitMs), "the removed alert of the add since never came");
    btOf(a)->replayHeldForTests(1);   // the one of the add before
    QVERIFY(settled(a));
    QVERIFY(settled(a));
    QVERIFY2(a.removed.size() == told, "the removed alert of the add before ended the add since");
    btOf(a)->replayHeldForTests();
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.size() == told + 1; }, kWaitMs), "the removal was never told");
    QVERIFY(settled(a));
    QVERIFY(!a.be->torrents().contains(id));
#endif
}

namespace {
// [readd-617] round 4: three files a, b, c in "Sample Show" (no edge of a file on the edge of a piece, as tst_bt_drop.cpp)
struct Three {
    static constexpr int kPiece = 64 * 1024;
    QString src, dl;
    QByteArray torrent, all;
    int lastOfB = 0;
    explicit Three(const QString &root)
    {
        src = root + QStringLiteral("/src");
        dl = root + QStringLiteral("/dl");
        QDir().mkpath(dl);
        const QString top = src + QStringLiteral("/Sample Show/");
        makeFile(top + QStringLiteral("a.bin"), 3 * kPiece + 5000, 94);
        makeFile(top + QStringLiteral("b.bin"), 9 * kPiece + 777, 95);
        makeFile(top + QStringLiteral("c.bin"), 5 * kPiece + 31, 96);
        torrent = makeTorrent(src + QStringLiteral("/Sample Show"), kPiece);
        for (const char *f : {"a.bin", "b.bin", "c.bin"}) {
            QFile x(top + QLatin1String(f));
            if (x.open(QIODevice::ReadOnly))
                all += x.readAll();
        }
        lastOfB = int((3 * kPiece + 5000 + 9 * kPiece + 777 - 1) / kPiece);
    }
    int pieces() const { return int((all.size() + kPiece - 1) / kPiece); }
    void give(Node &n, const QString &id, int upTo) const
    {
        for (int p = 0; p <= upTo; ++p)
            n.be->injectPiece(id, p, all.mid(qsizetype(p) * kPiece, kPiece));
    }
};
} // namespace

// [readd-617] round 4, item 7 (M6): removed and added again; the removed alert of the add before is held, libtorrent let
// it go, the add since went on, and drops a file it no longer wants (its step out of libtorrent: that removed alert is
// held too). The alert of the add before then comes: it names another handle, the drop's step does not take it
void TstBtReadd::removedAlertOfEarlierAddNotTakenByDropOfAddSince()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_HOLD)");
#else
    const QString root = freshDir(QStringLiteral("readd25"));
    const Three x(root);
    const QString second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    Node a(root + QStringLiteral("/a"));
    {
        EnvFor hold("MX_TEST_READD_HOLD", "removed,removed");
        a.create();
    }
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, x.torrent, x.dl, false, {0, 1}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.added.contains(id); }, kWaitMs));
    x.give(a, id, x.lastOfB);
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, x.torrent, second, false, {0, 1}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->heldForTests() == 1; }, kWaitMs), "the removed alert never came");
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->frontGoneForTests(id); }, kWaitMs), "libtorrent kept the torrent");
    btOf(a)->lookAsAtWatchTimeForTests();
    QVERIFY2(QTest::qWaitFor([&] { return a.added.count(id) == 2; }, kWaitMs), "the add since never went on");
    x.give(a, id, x.lastOfB);
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->watchedForTests(id) >= 2; }, kWaitMs), "a and b have no origin");
    a.be->setWantedFiles(id, {0, 2});
    QVERIFY(QTest::qWaitFor([&] { return !a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    a.be->dropFiles(id, {1});
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->heldForTests() == 2; }, kWaitMs), "the drop never took the torrent out");
    QVERIFY(btOf(a)->swapStepIsForTests(id, 4));   // Torrent::Swap::Removing
    btOf(a)->replayHeldForTests(1);   // the one of the add before
    QVERIFY(settled(a));
    QVERIFY2(btOf(a)->swapStepIsForTests(id, 4), "the removed alert of the add before ended the drop's step out of libtorrent");
    btOf(a)->replayHeldForTests();
    // its files are back in libtorrent: the drop's step is over (Released: the engine deletes, here nobody)
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->swapStepIsForTests(id, 0) || btOf(a)->swapStepIsForTests(id, 7); }, kWaitMs), "the drop never ended");
    QVERIFY(settled(a));
    QVERIFY(a.be->torrents().contains(id));
    QVERIFY(QFileInfo::exists(second + QStringLiteral("/Sample Show/a.bin")));
#endif
}

// [readd-617] round 4, item 7 (M12): a torrent that went on without its row (its files shared: keepWithoutRow) is removed
// and added again elsewhere. Its part file goes with its removal (nobody else has it: libtorrent's delete_partfile), also
// when the add since waits for it
void TstBtReadd::rowlessReaddedLeavesNoPartFile()
{
    const QString root = freshDir(QStringLiteral("readd26"));
    const Three x(root);
    const QString second = root + QStringLiteral("/second");
    QDir().mkpath(second);
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QString err;
    const QString id = a.be->addTorrent({}, x.torrent, x.dl, false, {0, 2}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.added.contains(id); }, kWaitMs));
    // a and c whole (the pieces on their edges hold bytes of b too: those go to the part file), b not
    for (int p = 0; p < x.pieces(); ++p)
        if (p <= 3 || p >= x.lastOfB)
            a.be->injectPiece(id, p, x.all.mid(qsizetype(p) * Three::kPiece, Three::kPiece));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, kWaitMs));
    QVERIFY(settled(a));
    const QString parts = x.dl + QStringLiteral("/.") + id + QStringLiteral(".parts");
    QVERIFY2(QTest::qWaitFor([&] { return QFileInfo::exists(parts); }, kWaitMs), "no part file");
    QList<mx::SharedFile> shared;
    for (const char *f : {"a.bin", "c.bin"}) {
        mx::SharedFile s;
        s.path = QFileInfo(x.dl + QStringLiteral("/Sample Show/") + QLatin1String(f)).absoluteFilePath();
        s.name = QFileInfo(s.path).fileName();
        s.size = QFileInfo(s.path).size();
        shared << s;
    }
    a.plugin->setSharedFiles(shared);
    QVERIFY(settled(a));
    QVERIFY2(QTest::qWaitFor([&] { return a.be->keepWithoutRow(id); }, kWaitMs), "it cannot go on without its row");
    QVERIFY2(QTest::qWaitFor([&] { return btOf(a)->rowlessForTests(id); }, kWaitMs), "it is not without its row");
    QVERIFY(settled(a));
    {
        HeldWorker hold(btOf(a));
        QVERIFY(hold.wait());
        a.be->removeTorrent(id, false);
        QCOMPARE(a.be->addTorrent({}, x.torrent, second, true, {0, 2}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return a.added.count(id) == 2; }, kWaitMs), "the add since never went on");
    QVERIFY(settled(a));
    QVERIFY2(!QFileInfo::exists(parts), "the part file of the torrent without its row stayed");
    QVERIFY(QFileInfo::exists(x.dl + QStringLiteral("/Sample Show/a.bin")));
}

// [rev-readd-617 r4] the rename of the show (Episode 7, 8 -> 21, 22) cut after its first file at the quit, while its
// removal and the add of the id again to `to` wait for it
static bool cutAtQuit(const Show &s, const QString &to)
{
    Node a(s.profile);
    {
        EnvFor stall("MX_TEST_READD_STALL_RENAME_AFTER", "1");
        a.create();
    }
    if (!a.start() || !renameRemoveReadd(a, s, to))
        return false;
    if (!QTest::qWaitFor([&] { return s.at(s.e21); }, kWaitMs) || !settled(a))
        return false;
    a.destroy();
    return s.at(s.e21) && s.at(s.e8) && s.removalWritten();
}

// [rev-readd-617 r4] the next start ends the cut rename and removes the add before (told to nobody) before the row adds
// the torrent again (a queued download is activated later, a paused one when the user resumes it); OctoMX ends in
// between. When the row adds it (the names it knows: the old ones, the same folder), the files are under the new names:
// it is to take them (as when the row adds it in the same session), not download them again beside files nobody tracks
void TstBtReadd::revRebaseKeptAcrossAQuitBeforeTheRowAdds()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_STALL_RENAME_AFTER)");
#else
    const Show s(QStringLiteral("rreadd1"), 211);
    QVERIFY(cutAtQuit(s, s.first));
    {
        Node b(s.profile);
        b.create();
        QVERIFY(b.start());
        QVERIFY2(QTest::qWaitFor([&] { return s.at(s.e21) && s.at(s.e22) && s.record().isEmpty(); }, kWaitMs),
                 "the one before did not end its rename and leave");
        QVERIFY(settled(b));
        QVERIFY(!b.be->torrents().contains(s.id));
        b.destroy();
    }
    Node c(s.profile);
    c.create();
    QVERIFY(c.start());
    QString err;
    QCOMPARE(c.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);   // as the row, activated now
    QVERIFY2(QTest::qWaitFor([&] { return c.added.contains(s.id); }, kWaitMs), "the add never came");
    QVERIFY(settled(c));
    const bool took = QTest::qWaitFor([&] { return c.snap(s.id).finished; }, 20000);
    const mx::TorrentSnapshot sn = c.snap(s.id);
    QStringList names;
    for (const auto &f : sn.files)
        names << QDir::fromNativeSeparators(f.path);
    QVERIFY2(took, qPrintable(QStringLiteral("the add did not take the files under the new names (it asks for: %1; on the disk: 21 %2, 22 %3)")
                                  .arg(names.join(QStringLiteral(", ")))
                                  .arg(s.at(s.e21))
                                  .arg(s.at(s.e22))));
    QCOMPARE(names, (QStringList{s.e21, s.e22}));
#endif
}

// [rev-readd-617 r4] kill points of the next start: the rename ended in the session before (K3: its record ends the
// rename, the removal is written down and has not run), and the next start dies right after it wrote the record again
// (applyNamesAt: the rename ended, crashAtEndSeam). The start after that: the add asks for the old names in the same folder
void TstBtReadd::revRebaseKeptWhenTheStartIsKilledAfterTheRenameRecord()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    const Show s(QStringLiteral("rreadd2"), 213);
    QVERIFY2(crashChild(s, s.first, false, {{QByteArray("MX_TEST_RENAME_CRASH_AT_END"), QByteArray("1")}}), "the child did not end at K3");
    QVERIFY(s.removalWritten());
    QVERIFY2(s.record().contains(QStringLiteral("namesFrom")), "K3: the record keeps no names from before the rename");
    QVERIFY2(crashStartChild(s, {{QByteArray("MX_TEST_RENAME_CRASH_AT_END"), QByteArray("1")}}), "the start did not end at its record");
    QVERIFY(s.removalWritten());
    nextStartAddsAgain(s, s.first, true);
#endif
}

// [rev-readd-617 r4] question 2 (e): K1 (in the rename, after its first file), then the next start dies in the rest of
// the rename too (after its file); the start after that converges: the rename ends, the one before leaves, the add comes
void TstBtReadd::revTwoStartsKilledInARowConverge()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    const Show s(QStringLiteral("rreadd3"), 215);
    QVERIFY2(crashChild(s, s.first, false, {{QByteArray("MX_TEST_RENAME_CRASH_AFTER"), QByteArray("1")}}), "the child did not end at K1");
    QVERIFY(s.at(s.e21) && s.at(s.e8));
    QVERIFY(s.removalWritten());
    QVERIFY2(crashStartChild(s, {{QByteArray("MX_TEST_RENAME_CRASH_AFTER"), QByteArray("1")}}), "the start did not end in the rest of the rename");
    QVERIFY(s.at(s.e21) && s.at(s.e22));
    QVERIFY(s.removalWritten());
    nextStartAddsAgain(s, s.first, true);
#endif
}

// [rev-readd-617 r4] question 4: the add since comes with a name of its own for file 0 (given before the add, as the
// add dialog's rename does), in the same folder. Its own name wins; file 1, asked under its old name, takes the new one
void TstBtReadd::revReaddWithItsOwnNamesKeepsThem()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    const Show s(QStringLiteral("rreadd4"), 217);
    const QString own = s.top + QStringLiteral("/Sample Show - Own Seven.bin");
    QVERIFY(cutAtQuit(s, s.first));
    Node b(s.profile);
    {
        EnvFor hold("MX_TEST_READD_HOLD", "removed");
        b.create();
    }
    QVERIFY(b.start());
    QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->knownForTests(s.id); }, kWaitMs), "the record was not restored");
    QVERIFY(settled(b));
    QVERIFY(!btOf(b)->shownForTests(s.id));
    QString err;
    QVERIFY2(b.be->renameTorrentFiles(s.id, {{0, own}}, &err), qPrintable(err));   // before the add: its own name
    QCOMPARE(b.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);
    QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->heldForTests() == 1; }, kWaitMs), "the one before never left");
    btOf(b)->replayHeldForTests();
    QVERIFY2(QTest::qWaitFor([&] { return b.added.contains(s.id); }, kWaitMs), "the add never came");
    QVERIFY(settled(b));
    QVERIFY2(QTest::qWaitFor([&] { return b.snap(s.id).files.size() == 2; }, kWaitMs), "no file list");
    const mx::TorrentSnapshot sn = b.snap(s.id);
    QCOMPARE(QDir::fromNativeSeparators(sn.files.at(0).path), own);
    QCOMPARE(QDir::fromNativeSeparators(sn.files.at(1).path), s.e22);
    QVERIFY2(s.at(s.e21) && s.at(s.e22), "a file of the one before went");
#endif
}

// [rev-readd-617 r4] question 4: the add since goes to another folder: it takes none of the names the one before renamed
// its files to in its own folder (the files there are not its own)
void TstBtReadd::revReaddInAnotherFolderTakesNoRenamedNames()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    const Show s(QStringLiteral("rreadd5"), 219);
    QVERIFY(cutAtQuit(s, s.second));
    nextStartAddsAgain(s, s.second, true);
    // nextStartAddsAgain has ended its node: the record of the add since says which names it has
    const QJsonObject names = s.record().value(QStringLiteral("names")).toObject();
    QVERIFY2(names.isEmpty(), qPrintable(QStringLiteral("the add in another folder took names: ") + QString::fromUtf8(QJsonDocument(names).toJson(QJsonDocument::Compact))));
    QVERIFY(!s.record().value(QStringLiteral("namesUntold")).toBool());
#endif
}

// [rev-readd-617 r4] question 2 (d): the rest of the cut rename fails at the next start (MX_TEST_READD_RENAME_FAIL_AT=0:
// a target that cannot be made, a drive away). The one before leaves all the same, the add since comes (it does not wait
// for ever) and no file is lost. Reported, not asserted: whether the add takes file 0 where the cut rename left it
void TstBtReadd::revFailedRestAtStartStillLeaves()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    const Show s(QStringLiteral("rreadd6"), 221);
    QVERIFY(cutAtQuit(s, s.first));
    Node b(s.profile);
    {
        EnvFor fail("MX_TEST_READD_RENAME_FAIL_AT", "0");
        b.create();
    }
    QVERIFY(b.start());
    // (no wait for the restore: with the rest failing at once the one before may have left already)
    QString err;
    QCOMPARE(b.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);
    QVERIFY2(QTest::qWaitFor([&] { return b.added.contains(s.id); }, kWaitMs), "the add since never came: it waits for the one before");
    QVERIFY(settled(b));
    QVERIFY2((s.at(s.e7) || s.at(s.e21)) && (s.at(s.e8) || s.at(s.e22)), "a file was lost");
    const bool took = QTest::qWaitFor([&] { return b.snap(s.id).finished; }, kWaitMs);
    QStringList names;
    for (const auto &f : b.snap(s.id).files)
        names << QDir::fromNativeSeparators(f.path);
    qInfo("rev r4 2(d): the add %s; it asks for %s; on the disk e7 %d e8 %d e21 %d e22 %d", took ? "took the files" : "did NOT take the files",
          qPrintable(names.join(QStringLiteral(", "))), s.at(s.e7), s.at(s.e8), s.at(s.e21), s.at(s.e22));
    // [readd-617] r5 (F3): file 0 where the cut rename left it (Episode 21), file 1 where the failed rest left it (Episode
    // 8): the add takes both, nothing is downloaded again
    QVERIFY2(took, "the add did not take the files where they are");
    QCOMPARE(names, (QStringList{s.e21, s.e8}));
    QVERIFY2(!s.at(s.e7), "file 0 was downloaded again under its old name");
    QVERIFY(!leftNote(s));
#endif
}

// [readd-617] r5: c has the show from the first folder (added or restored): it finishes with the files under the names the
// rename of the one before gave them, nothing is downloaded again, the engine is told the names and the record forgets
// that they were untold once the engine has them; the note of the left names is gone
void TstBtReadd::takesTheNewNames(Node &c, const Show &s, const QStringList &renamed)
{
    QVERIFY2(QTest::qWaitFor([&] { return c.snap(s.id).finished; }, kWaitMs), "the add did not take the files under the new names");
    QStringList names;
    for (const auto &f : c.snap(s.id).files)
        names << QDir::fromNativeSeparators(f.path);
    QCOMPARE(names, (QStringList{s.e21, s.e22}));
    QVERIFY2(QTest::qWaitFor([&] { return renamed.contains(s.id); }, kWaitMs), "the names were never told");
    QVERIFY(settled(c));
    QVERIFY2(engineTakesNames(c, s.id), "the snapshot never said the names are untold");   // r6: as the engine's row
    QVERIFY2(QTest::qWaitFor([&] { return !s.record().value(QStringLiteral("namesUntold")).toBool(); }, kWaitMs), "the record still says the names are untold");
    QVERIFY2(!s.at(s.e7) && !s.at(s.e8), "a file was downloaded again under its old name");
    QVERIFY2(!leftNote(s), "the note of the left names stayed");
}

// [readd-617] r5 (F1-F3, F5): the kill points of the note of left names and of the names told after the add. A child dies
// at each (MX_TEST_READD_CRASH_AT), the start after it converges:
//   4  the note written, the record of the one before not yet gone (it leaves again at the next start, the note again)
//   5  the record gone, the note there (the row's add in a later session takes it)
//   6  the add since took the names (its record), the note not yet gone (the start removes it: no second use)
//   7  the add since told the names, the engine has not taken them (the record still says untold: told at the start)
void TstBtReadd::noteKillPoints_data()
{
    QTest::addColumn<int>("seam");
    QTest::newRow("4 note written") << 4;
    QTest::newRow("5 record gone") << 5;
    QTest::newRow("6 note used") << 6;
    QTest::newRow("7 names posted") << 7;
}

void TstBtReadd::noteKillPoints()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_CRASH_AT)");
#else
    QFETCH(int, seam);
    const Show s(QStringLiteral("rreadd7-%1").arg(seam), 231 + 2 * quint32(seam));
    QVERIFY(cutAtQuit(s, s.first));
    const QList<QPair<QByteArray, QByteArray>> env{{QByteArray("MX_TEST_READD_CRASH_AT"), QByteArray::number(seam)}};
    if (seam <= 5) {
        QVERIFY2(crashStartChild(s, env), "the start did not end at the seam");
        QVERIFY2(leftNote(s), "no note of the left names");
        if (seam == 4)
            QVERIFY(s.removalWritten());
        else
            QVERIFY(s.record().isEmpty());
    } else {
        QVERIFY(leaveAtStart(s));
        QVERIFY2(leftNote(s), "no note of the left names");
        QVERIFY2(crashAddChild(s, env), "the add did not end at the seam");
        QCOMPARE(s.recordSavePath(), QDir::cleanPath(s.first));
        QCOMPARE(s.record().value(QStringLiteral("names")).toObject().size(), 2);
        QVERIFY2(s.record().value(QStringLiteral("namesUntold")).toBool(), "the record forgot the names are untold before the engine had them");
        QCOMPARE(leftNote(s), seam == 6);
    }
    Node c(s.profile);
    c.create();
    QStringList renamed;
    QObject::connect(c.ev, &mx::TorrentEvents::torrentRenamed, c.ev, [&renamed](const QString &id, bool ok, const QString &) {
        if (ok)
            renamed << id;
    });
    QVERIFY(c.start(kWaitMs));
    if (seam == 4)
        QVERIFY2(QTest::qWaitFor([&] { return s.record().isEmpty(); }, kWaitMs), "the one before did not leave again");
    if (seam <= 5) {
        QVERIFY(settled(c));
        QVERIFY2(leftNote(s), "the note of the left names went before the add");
        QString err;
        QCOMPARE(c.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);   // as the row, activated now
    }
    QVERIFY2(QTest::qWaitFor([&] { return c.added.contains(s.id); }, kWaitMs), "no torrent of the id");
    takesTheNewNames(c, s, renamed);
#endif
}

// [readd-617] r5: a note of left names goes at the start when no row has its torrent (TorrentBackend::torrentsWithRows, as
// the engine calls it once it knows its rows), and none is written once that is known (MX_TEST_READD_HOLD=leave: the one
// before waits at its removal until the rows are known); a row that has the torrent keeps it
void TstBtReadd::notesOfTorrentsNoRowHasGo()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_HOLD)");
#else
    for (const bool row : {true, false}) {
        const Show s(QStringLiteral("rreadd8-%1").arg(int(row)), 251 + quint32(row));
        QVERIFY(cutAtQuit(s, s.first));
        {
            Node b(s.profile);
            {
                EnvFor hold("MX_TEST_READD_HOLD", "leave");
                b.create();
            }
            QVERIFY(b.start(kWaitMs));
            QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->heldForTests() == 1; }, kWaitMs), "the one before never came to its removal");
            b.be->torrentsWithRows(row ? QStringList{s.id} : QStringList{});
            QVERIFY(settled(b));
            btOf(b)->replayHeldForTests();
            QVERIFY2(QTest::qWaitFor([&] { return s.record().isEmpty(); }, kWaitMs), "the one before did not leave");
            QVERIFY(settled(b));
            QCOMPARE(leftNote(s), row);
        }
        if (!row)
            continue;
        {
            Node c(s.profile);
            c.create();
            QVERIFY(c.start(kWaitMs));
            c.be->torrentsWithRows({s.id});
            QVERIFY(settled(c));
            QVERIFY2(leftNote(s), "the note went though a row has the torrent");
        }
        Node d(s.profile);
        d.create();
        QVERIFY(d.start(kWaitMs));
        d.be->torrentsWithRows({});
        QVERIFY(settled(d));
        QVERIFY2(!leftNote(s), "the note stayed though no row has the torrent");
        QString err;
        QCOMPARE(d.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);
        QVERIFY2(QTest::qWaitFor([&] { return d.added.contains(s.id); }, kWaitMs), "the add never came");
        QVERIFY(settled(d));
        QVERIFY2(s.record().value(QStringLiteral("names")).toObject().isEmpty(), "the add took names without a note");
    }
#endif
}

// [readd-617] r5 (F6): the record of the one before says it starts later (Record::startAfter, as a change to "only over
// I2P" writes it): one that only leaves never waits for that, it ends its rename and leaves at once
void TstBtReadd::leavingAddNeverWaitsToStart()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    const Show s(QStringLiteral("rreadd9"), 261);
    QVERIFY(cutAtQuit(s, s.first));
    {
        QJsonObject rec = s.record();
        QVERIFY(!rec.isEmpty());
        rec.insert(QStringLiteral("startAfter"), QDateTime::currentMSecsSinceEpoch() + 24LL * 3600 * 1000);
        QFile f(s.profile + QStringLiteral("/bt/torrents/") + s.id + QStringLiteral(".json"));
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(rec).toJson());
    }
    QVERIFY2(leaveAtStart(s), "the one before waited to start: it neither ended its rename nor left");
    QVERIFY(leftNote(s));
#endif
}

// [readd-617] r5 (F4): an add that is in libtorrent only to leave tells nobody of itself: no announce to a tracker (one of
// this test's own, given to every torrent: the user's trackers, nodes.json), none on the DHT (FakeDht), no connection to a peer the
// tracker names, and a peer that connects with its info hash gets no answer; it is paused, not auto managed, without
// trackers, DHT, LSD and PEX (BtPlugin::quietForTests), and its step ends so (MX_TEST_READD_HOLD=leave holds its removal
// once the step is done). The states: K1 (the next start ends the rename that held it, then removes it: the end of the
// rename does not run it again), K3 (the next start ends nothing and removes it), K4 (the removal began before the
// stop), drop (removed while libtorrent takes it out for a drop: it comes back to put the files back, then leaves). A
// torrent of another id added after it (running) is announced, found on the DHT, connects to the peer and answers the
// peer: what the leaving one did not do, it would have done by then. Every address is on the loopback (127.0.0.0/8)
void TstBtReadd::leavingAddIsQuiet_data()
{
    QTest::addColumn<QString>("state");
    QTest::newRow("K1") << QStringLiteral("K1");
    QTest::newRow("K3") << QStringLiteral("K3");
    QTest::newRow("K4") << QStringLiteral("K4");
    QTest::newRow("drop") << QStringLiteral("drop");
}

void TstBtReadd::leavingAddIsQuiet()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (MX_TEST_READD_HOLD)");
#else
    QFETCH(QString, state);
    dhttest::FakeDht dht;
    // every address on the loopback; macOS has only 127.0.0.1 there: the row goes on without the DHT (a tracker and a
    // peer on other ports of 127.0.0.1)
    const bool withDht = dht.start(128, 127);
    if (!withDht)
        qInfo("the addresses 127.100.0.1 and on cannot be bound here: without the DHT");
    const auto at = [withDht](const char *a) { return QHostAddress(QString::fromLatin1(withDht ? a : "127.0.0.1")); };
    const QHostAddress own = at("127.0.0.1"), trackerAt = at("127.0.0.2"), peerAt = at("127.0.0.3"), prober = at("127.0.0.4");
    CountingPeer peer;
    QVERIFY(peer.start(peerAt));
    CountingTracker tracker;
    tracker.peer = peerAt;
    tracker.peerPort = peer.serverPort();
    QVERIFY(tracker.start(trackerAt));
    const bool drop = state == QLatin1String("drop");
    const QString root = drop ? freshDir(QStringLiteral("rreadd10-drop")) : QString();
    QString id, profile;
    QByteArray torrent;
    std::unique_ptr<Show> s;
    // the drop's torrent (as quitWhileDropWaitsLeavesNothingOfTheOneBefore)
    const QString src = root + QStringLiteral("/src"), dl = root + QStringLiteral("/dl");
    constexpr int kPiece = 64 * 1024;
    QByteArray all;
    int lastOfB = 0;
    if (drop) {
        QDir().mkpath(dl);
        const QString top = src + QStringLiteral("/Sample Show/");
        makeFile(top + QStringLiteral("a.bin"), 3 * kPiece + 5000, 194);
        makeFile(top + QStringLiteral("b.bin"), 9 * kPiece + 777, 195);
        makeFile(top + QStringLiteral("c.bin"), 5 * kPiece + 31, 196);
        torrent = makeTorrent(src + QStringLiteral("/Sample Show"), kPiece);
        for (const char *f : {"a.bin", "b.bin", "c.bin"}) {
            QFile x(top + QLatin1String(f));
            QVERIFY(x.open(QIODevice::ReadOnly));
            all += x.readAll();
        }
        lastOfB = int((3 * kPiece + 5000 + 9 * kPiece + 777 - 1) / kPiece);
        id = infoHashOf(torrent);
        profile = root + QStringLiteral("/a");
    } else {
        s = std::make_unique<Show>(QStringLiteral("rreadd10-") + state, 271 + 2 * quint32(state.at(1).digitValue()));
        const QByteArray seam = state == QLatin1String("K1")   ? QByteArray("MX_TEST_RENAME_CRASH_AFTER")
                                : state == QLatin1String("K3") ? QByteArray("MX_TEST_RENAME_CRASH_AT_END")
                                                               : QByteArray("MX_TEST_READD_CRASH_AT");
        QVERIFY2(crashChild(*s, s->first, false, {{seam, state == QLatin1String("K4") ? QByteArray("2") : QByteArray("1")}}), "the child did not end at the seam");
        QVERIFY(s->removalWritten());
        id = s->id;
        profile = s->profile;
        torrent = s->torrent;
    }
    const QByteArray key = QByteArray::fromHex(id.toLatin1());
    {   // the user's trackers (the servers list): given to every torrent that is not private, also a restored one
        QDir().mkpath(profile + QStringLiteral("/bt"));
        QFile nodes(profile + QStringLiteral("/bt/nodes.json"));
        QVERIFY(nodes.open(QIODevice::WriteOnly | QIODevice::Truncate));
        nodes.write(QJsonDocument(QJsonObject{{QStringLiteral("trackers"), QJsonArray{tracker.url()}}}).toJson());
    }
    Node b(profile);
    {
        EnvFor hold("MX_TEST_READD_HOLD", drop ? "removed,leave" : "leave");
        b.create();
    }
    if (withDht) {
        b.settings.setValue(QString(keys::bt::Dht), true);
        b.settings.setValue(QString(keys::bt::DhtBootstrapNodes), dht.bootstrap(8));
    }
    QVERIFY(b.start(kWaitMs));
    QVERIFY2(!withDht || QTest::qWaitFor([&] { return b.plugin->status().peers >= 8; }, 60000), "the program's DHT found no nodes");
    int announced = 0, asked = 0, dialled = 0;
    if (drop) {
        QString err;
        QCOMPARE(b.be->addTorrent({}, torrent, dl, false, {0, 1}, &err), id);
        QVERIFY(QTest::qWaitFor([&] { return b.added.contains(id); }, kWaitMs));
        for (int p = 0; p <= lastOfB; ++p)
            b.be->injectPiece(id, p, all.mid(qsizetype(p) * kPiece, kPiece));
        QVERIFY2(QTest::qWaitFor([&] { return b.done.value(id).size() == lastOfB + 1; }, kWaitMs), "the pieces were never written");
        QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->watchedForTests(id) >= 2; }, kWaitMs), "a and b have no origin");
        QVERIFY(QTest::qWaitFor([&] { return b.snap(id).finished; }, kWaitMs));
        b.be->setWantedFiles(id, {0, 2});
        QVERIFY(QTest::qWaitFor([&] { return !b.snap(id).finished; }, kWaitMs));
        // it ran openly: what it told the tracker and the DHT so far is not the leaving one's
        QVERIFY2(QTest::qWaitFor([&] { return tracker.announces.value(key) > 0; }, kWaitMs), "the running add never reached the tracker");
        QVERIFY(settled(b));
        b.be->dropFiles(id, {1});
        QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->heldForTests() == 1; }, kWaitMs), "the drop never took the torrent out");
        QVERIFY(settled(b));
        announced = tracker.announces.value(key);
        asked = dht.askedFor.value(key) + dht.announcedTimes.value(key);
        dialled = peer.handshakes.value(key);
        b.be->removeTorrent(id, false);   // while libtorrent takes it out for the drop
        QVERIFY(settled(b));
        btOf(b)->replayHeldForTests(1);   // out: it comes back to put the files back, then leaves
        QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->heldForTests() == 2; }, kWaitMs), "the files of the drop were not put back while it was paused");
    } else {
        QVERIFY2(QTest::qWaitFor([&] { return btOf(b)->heldForTests() == 1; }, kWaitMs), "the one before did not end its step while paused");
        QVERIFY(s->at(s->e21) && s->at(s->e22));
    }
    QVERIFY(settled(b));
    QVERIFY2(btOf(b)->quietForTests(id, true), "the one that leaves is not quiet in libtorrent");
    // another torrent, added now and running: announced, asked for on the DHT, connected to the peer
    const QString other = (drop ? root : s->root) + QStringLiteral("/other");
    QDir().mkpath(other + QStringLiteral("/src"));
    QDir().mkpath(other + QStringLiteral("/dl"));
    const QByteArray otherTorrent = oneFileTorrent(other + QStringLiteral("/src"), 281);
    QString err;
    const QString otherId = b.be->addTorrent({}, otherTorrent, other + QStringLiteral("/dl"), false, {}, &err);
    QVERIFY2(!otherId.isEmpty(), qPrintable(err));
    const QByteArray otherKey = QByteArray::fromHex(otherId.toLatin1());
    const bool seen = QTest::qWaitFor([&] { return tracker.announces.value(otherKey) > 0 && (!withDht || dht.askedFor.value(otherKey) > 0) && peer.handshakes.value(otherKey) > 0; }, kWaitMs);
    qInfo("the torrent added after it: %d announces, %d DHT asks, %d connections to the peer", tracker.announces.value(otherKey), dht.askedFor.value(otherKey),
          peer.handshakes.value(otherKey));
    QVERIFY2(seen, "the torrent added after it was not announced, asked for and connected");
    QVERIFY2(answersHandshake(prober, own, quint16(b.plugin->status().listenPort), otherKey), "the running torrent did not answer a peer");
    QVERIFY2(!answersHandshake(prober, own, quint16(b.plugin->status().listenPort), key), "the one that leaves answered a peer");
    QCOMPARE(tracker.announces.value(key), announced);
    QCOMPARE(dht.askedFor.value(key) + dht.announcedTimes.value(key), asked);
    QCOMPARE(peer.handshakes.value(key), dialled);
    QVERIFY(btOf(b)->quietForTests(id, true));
    // it leaves; the add of the id since runs and is announced (the counts see this info hash)
    if (!drop)
        QCOMPARE(b.be->addTorrent({}, torrent, s->first, false, {}, &err), id);   // as the engine's row
    btOf(b)->replayHeldForTests();
    if (drop) {
        QVERIFY2(QTest::qWaitFor([&] { return b.removed.contains(id); }, kWaitMs), "the one that leaves never left");
        QCOMPARE(b.be->addTorrent({}, torrent, dl, false, {}, &err), id);
    }
    QVERIFY2(QTest::qWaitFor([&] { return b.added.count(id) == (drop ? 2 : 1); }, kWaitMs), "the add since never came");
    QVERIFY2(QTest::qWaitFor([&] { return tracker.announces.value(key) > announced; }, kWaitMs), "the add since was not announced");
#endif
}

// [rev-readd-617 r5] item 1: the note of left names is not proof that a file is the torrent's. The one before left its
// files renamed (Episode 21, 22) and its note; before the row adds the torrent again the user deletes Episode 21 by hand
// and puts a file of their own under that name (another size, other bytes). The add (old names, same folder) must not take
// that file as its own: piece 0, delivered as another network's source delivers it, is not written into the user's file
static void revStaleNoteBody(bool &ran)
{
    ran = false;
    const Show s(QStringLiteral("rreadd7"), 223);
    QVERIFY(cutAtQuit(s, s.first));
    QVERIFY(leaveAtStart(s));
    QVERIFY2(leftNote(s), "no note of the left names");
    const QString user = s.first + QLatin1Char('/') + s.e21;
    QVERIFY(QFile::remove(user));
    makeFile(user, 100 * 1024 + 3, 9999);   // the user's own file under that name
    const QByteArray before = readRange(user, 0, 200 * 1024);
    const QString orig = s.root + QStringLiteral("/orig7.bin");
    makeFile(orig, 300 * 1024 + 11, 223);   // the bytes of Episode 7 (Show: seed 223)
    Node c(s.profile);
    c.create();
    QVERIFY(c.start());
    QString err;
    QCOMPARE(c.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);   // as the row, later
    QVERIFY2(QTest::qWaitFor([&] { return c.added.contains(s.id); }, kWaitMs), "the add never came");
    QVERIFY(settled(c));
    const mx::TorrentSnapshot sn = c.snap(s.id);
    qInfo("rev r5: file 0 of the add is %s", sn.files.isEmpty() ? "-" : qPrintable(QDir::fromNativeSeparators(sn.files.at(0).path)));
    c.be->injectPiece(s.id, 0, readRange(orig, 0, 64 * 1024));
    QVERIFY2(QTest::qWaitFor([&] { return c.done.value(s.id).contains(0) || c.failed.value(s.id).contains(0); }, kWaitMs), "piece 0 never ended");
    QVERIFY(settled(c));
    QVERIFY2(readRange(user, 0, 200 * 1024) == before, "the add wrote into a file of the user's (it took it on the note's word)");
    ran = true;
}

void TstBtReadd::revStaleNoteNeverAdoptsAFileOfTheUser()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    bool ran = false;
    revStaleNoteBody(ran);
#endif
}

// [readd-617] r6 (review G1): the add takes a name the one before left a file under only for that very file, unchanged
// (the same file by the system's identity, the same size and change time). Each row changes the file under Episode 21
// between the start the one before left at and the row's add; the add then asks for Episode 7 for file 0 (the name it
// asks for, as without a note: it downloads what it misses there), takes Episode 22 for file 1 (untouched), and never
// writes into the file under Episode 21:
//   gone      the file is not there any more
//   replaced  deleted by hand, another file of the same size (other bytes, another modification time) put there
//   copy      a copy of it put back over it, with its size, bytes and modification time (cp -p): another file all the same
//   edited    one byte written into it in place (the same file, the same size: its change time moves)
//   touched   only its modification time set back in place (the change time moves all the same)
void TstBtReadd::leftNameTakenOnlyForTheFileItLeft_data()
{
    QTest::addColumn<QString>("change");
    QTest::addColumn<int>("n");
    QTest::newRow("gone") << QStringLiteral("gone") << 0;
    QTest::newRow("replaced") << QStringLiteral("replaced") << 1;
    QTest::newRow("copy") << QStringLiteral("copy") << 2;
    QTest::newRow("edited") << QStringLiteral("edited") << 3;
    QTest::newRow("touched") << QStringLiteral("touched") << 4;
}

void TstBtReadd::leftNameTakenOnlyForTheFileItLeft()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    QFETCH(QString, change);
    QFETCH(int, n);
    const Show s(QStringLiteral("rreadd11-%1").arg(n), 301 + 2 * quint32(n));
    QVERIFY(cutAtQuit(s, s.first));
    QVERIFY(leaveAtStart(s));
    QVERIFY2(leftNote(s), "no note of the left names");
    const QString f21 = s.first + QLatin1Char('/') + s.e21;
    const QByteArray had = wholeFile(f21);
    const QDateTime mtime = QFileInfo(f21).lastModified();
    if (change == QLatin1String("gone")) {
        QVERIFY(QFile::remove(f21));
    } else if (change == QLatin1String("replaced")) {
        QVERIFY(QFile::remove(f21));
        QByteArray other = had;
        for (qsizetype i = 0; i < other.size(); i += 4096)
            other[i] = char(other.at(i) ^ 0x5a);
        QFile f(f21);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(other) == other.size());
        f.close();
        QVERIFY(f.open(QIODevice::ReadWrite) && f.setFileTime(mtime.addSecs(-3600), QFileDevice::FileModificationTime));
    } else if (change == QLatin1String("copy")) {
        const QString tmp = s.first + QStringLiteral("/copy.tmp");
        QVERIFY(QFile::copy(f21, tmp));
        {
            QFile f(tmp);
            QVERIFY(f.open(QIODevice::ReadWrite) && f.setFileTime(mtime, QFileDevice::FileModificationTime));
        }
        QVERIFY(QFile::remove(f21));
        QVERIFY(QFile::rename(tmp, f21));
        QCOMPARE(QFileInfo(f21).lastModified(), mtime);
        QCOMPARE(wholeFile(f21), had);
    } else if (change == QLatin1String("edited")) {
        QFile f(f21);
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(100));
        QVERIFY(f.write(QByteArray(1, char(had.at(100) ^ 0x01))) == 1);
    } else {
        QFile f(f21);
        QVERIFY(f.open(QIODevice::ReadWrite) && f.setFileTime(mtime.addSecs(-60), QFileDevice::FileModificationTime));
    }
    const QByteArray before = wholeFile(f21);
    Node c(s.profile);
    c.create();
    QVERIFY(c.start(kWaitMs));
    QString err;
    QCOMPARE(c.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);   // as the row
    QVERIFY2(QTest::qWaitFor([&] { return c.added.contains(s.id); }, kWaitMs), "the add never came");
    QVERIFY(settled(c));
    QCOMPARE(pathsOf(c.snap(s.id)), (QStringList{s.e7, s.e22}));
    QVERIFY2(!c.snap(s.id).finished, "the add has file 0 without downloading it");
    QCOMPARE(wholeFile(f21), before);
    QCOMPARE(s.at(s.e21), change != QLatin1String("gone"));
    QVERIFY2(!leftNote(s), "the note of the left names stayed");
    QVERIFY2(s.record().value(QStringLiteral("namesUntold")).toBool(), "the name taken for file 1 is not to be told");
#endif
}

// [readd-617] r6 (review G1): never two files under one name. The note made by hand names Episode 21 (the very file, its
// identity) as the place of both files: neither name is taken (each file keeps the name the add asks for)
void TstBtReadd::leftNameNeverTwoFilesUnderOneName()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    const Show s(QStringLiteral("rreadd12"), 313);
    QVERIFY(cutAtQuit(s, s.first));
    QVERIFY(leaveAtStart(s));
    QJsonObject note = readNote(s);
    QJsonObject files = note.value(QStringLiteral("files")).toObject();
    QVERIFY2(files.contains(QStringLiteral("0")) && files.contains(QStringLiteral("1")), "the note lacks a file");
    QJsonObject one = files.value(QStringLiteral("1")).toObject();
    const QJsonObject zero = files.value(QStringLiteral("0")).toObject();
    QVERIFY(zero.contains(QStringLiteral("ident")));
    one.insert(QStringLiteral("now"), zero.value(QStringLiteral("now")));
    one.insert(QStringLiteral("ident"), zero.value(QStringLiteral("ident")));
    files.insert(QStringLiteral("1"), one);
    note.insert(QStringLiteral("files"), files);
    QVERIFY(writeNote(s, note));
    const QByteArray had = wholeFile(s.first + QLatin1Char('/') + s.e21);
    Node c(s.profile);
    c.create();
    QVERIFY(c.start(kWaitMs));
    QString err;
    QCOMPARE(c.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);
    QVERIFY2(QTest::qWaitFor([&] { return c.added.contains(s.id); }, kWaitMs), "the add never came");
    QVERIFY(settled(c));
    QCOMPARE(pathsOf(c.snap(s.id)), (QStringList{s.e7, s.e8}));
    QCOMPARE(wholeFile(s.first + QLatin1Char('/') + s.e21), had);
    QVERIFY(!s.record().value(QStringLiteral("namesUntold")).toBool());
    QVERIFY(!leftNote(s));
#endif
}

// [readd-617] r6: the name a note gives is taken only when it keeps the Windows name rules (on every system): the file
// left under Episode 21 is moved by hand to such a name and the note made to name it there, with its identity (so that
// only the rule can refuse it). "plain" is the control: a name the rules take is taken
void TstBtReadd::leftNameKeepsTheNameRules_data()
{
    QTest::addColumn<QString>("leaf");
    QTest::addColumn<bool>("taken");
    QTest::addColumn<int>("n");
    QTest::newRow("plain") << QStringLiteral("Sample Show - Episode 31.bin") << true << 0;
    QTest::newRow("drive") << QStringLiteral("C:Sample Show - Episode 31.bin") << false << 1;
    QTest::newRow("stream") << QStringLiteral("Sample Show - Episode 31.bin:x") << false << 2;
    QTest::newRow("trailing dot") << QStringLiteral("Sample Show - Episode 31.bin.") << false << 3;
    QTest::newRow("trailing space") << QStringLiteral("Sample Show - Episode 31.bin ") << false << 4;
    QTest::newRow("device") << QStringLiteral("CON.bin") << false << 5;
    QTest::newRow("backslash") << QStringLiteral("Sample\\Show - Episode 31.bin") << false << 6;
}

void TstBtReadd::leftNameKeepsTheNameRules()
{
#if !defined(MX_TEST_HOOKS)
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    QFETCH(QString, leaf);
    QFETCH(bool, taken);
    QFETCH(int, n);
#ifdef Q_OS_WIN
    if (!taken)
        QSKIP("Windows makes no file of that name (the rule is the same there: tested on Linux and macOS)");
#endif
    const Show s(QStringLiteral("rreadd13-%1").arg(n), 321 + 2 * quint32(n));
    QVERIFY(cutAtQuit(s, s.first));
    QVERIFY(leaveAtStart(s));
    const QString odd = s.top + QLatin1Char('/') + leaf;
    QVERIFY(QFile::rename(s.first + QLatin1Char('/') + s.e21, s.first + QLatin1Char('/') + odd));
    const QByteArray had = wholeFile(s.first + QLatin1Char('/') + odd);
    const mx::FileIdentity id = mx::fileIdentityOf(s.first + QLatin1Char('/') + odd);
    QVERIFY(id.known);
    QJsonObject note = readNote(s);
    QJsonObject files = note.value(QStringLiteral("files")).toObject();
    QJsonObject zero = files.value(QStringLiteral("0")).toObject();
    zero.insert(QStringLiteral("now"), odd);
    zero.insert(QStringLiteral("ident"), QJsonObject::fromVariantMap(id.toVariant()));
    files.insert(QStringLiteral("0"), zero);
    note.insert(QStringLiteral("files"), files);
    QVERIFY(writeNote(s, note));
    Node c(s.profile);
    c.create();
    QVERIFY(c.start(kWaitMs));
    QString err;
    QCOMPARE(c.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);
    QVERIFY2(QTest::qWaitFor([&] { return c.added.contains(s.id); }, kWaitMs), "the add never came");
    QVERIFY(settled(c));
    QCOMPARE(pathsOf(c.snap(s.id)), (QStringList{taken ? odd : s.e7, s.e22}));
    if (taken)
        QVERIFY2(QTest::qWaitFor([&] { return c.snap(s.id).finished; }, kWaitMs), "the add did not take the file under the name");
    else
        QCOMPARE(wholeFile(s.first + QLatin1Char('/') + odd), had);
#endif
}

// [readd-617] r6: the facade's check of a rename (TorrentBackend::renameTorrentFiles) keeps the same rules: a part the
// rename gives that breaks them is refused (a drive "C:x", a stream, a trailing dot or space); a part the torrent has is
// kept as it is (on Linux a torrent's own folder may hold ':'); names given before the add are held and the add keeps
// only those that keep the rules (Worker::keepNameRules)
void TstBtReadd::renameKeepsTheNameRules()
{
    const Show s(QStringLiteral("rreadd14"), 341);
    Node a(s.profile);
    a.create();
    QVERIFY(a.start(kWaitMs));
    QString err;
    QCOMPARE(a.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);
    QVERIFY2(QTest::qWaitFor([&] { return a.snap(s.id).finished; }, kWaitMs), "the show did not finish");
    QVERIFY(settled(a));
    for (const QString &bad : {QStringLiteral("Sample Show/C:Sample Show - Episode 31.bin"), QStringLiteral("Sample Show/Sample Show - Episode 31.bin:x"),
                               QStringLiteral("Sample Show/Sample Show - Episode 31.bin."), QStringLiteral("Sample Show/Sample Show - Episode 31.bin "),
                               QStringLiteral("Sample Show./Sample Show - Episode 7.bin"), QStringLiteral("C:/Sample Show - Episode 31.bin")}) {
        err.clear();
        QVERIFY2(!a.be->renameTorrentFiles(s.id, {{0, bad}}, &err), qPrintable(QStringLiteral("taken: ") + bad));
        QVERIFY(!err.isEmpty());
    }
    QVERIFY(settled(a));
    QCOMPARE(pathsOf(a.snap(s.id)), (QStringList{s.e7, s.e8}));
    a.destroy();
    // names given before the add (as the engine's row gives its names): held, and at the add only those that keep the rules
    const Show t(QStringLiteral("rreadd14b"), 343);
    Node b(t.profile);
    b.create();
    QVERIFY(b.start(kWaitMs));
    QVERIFY(b.be->renameTorrentFiles(t.id, {{0, QStringLiteral("Sample Show/C:Sample Show - Episode 31.bin")}, {1, t.e22}}, &err));
    QCOMPARE(b.be->addTorrent({}, t.torrent, t.first, false, {}, &err), t.id);
    QVERIFY2(QTest::qWaitFor([&] { return b.added.contains(t.id); }, kWaitMs), "the add never came");
    QVERIFY(settled(b));
    QCOMPARE(pathsOf(b.snap(t.id)), (QStringList{t.e7, t.e22}));
    b.destroy();
#ifndef Q_OS_WIN
    // a torrent whose own folder holds ':' (Linux and macOS make it): a rename of a file inside it keeps that part
    const QString root = freshDir(QStringLiteral("rreadd14c"));
    makeFile(root + QStringLiteral("/first/Sample: Show/Sample Show - Episode 7.bin"), 100 * 1024 + 1, 345);
    const QByteArray tor = makeTorrent(root + QStringLiteral("/first/Sample: Show"), 64 * 1024);
    const QString id = infoHashOf(tor);
    Node d(root + QStringLiteral("/a"));
    d.create();
    QVERIFY(d.start(kWaitMs));
    QCOMPARE(d.be->addTorrent({}, tor, root + QStringLiteral("/first"), false, {}, &err), id);
    QVERIFY2(QTest::qWaitFor([&] { return d.snap(id).finished; }, kWaitMs), "the torrent did not finish");
    QVERIFY(settled(d));
    QStringList answers;
    QObject::connect(d.ev, &mx::TorrentEvents::torrentRenamed, d.ev, [&answers](const QString &i, bool ok, const QString &) { answers << i + (ok ? QStringLiteral(" ok") : QStringLiteral(" no")); });
    QVERIFY2(d.be->renameTorrentFiles(id, {{0, QStringLiteral("Sample: Show/Sample Show - Episode 31.bin")}}, &err), qPrintable(err));
    QVERIFY2(QTest::qWaitFor([&] { return !answers.isEmpty(); }, kWaitMs), "the rename never ended");
    QCOMPARE(answers, QStringList{id + QStringLiteral(" ok")});
    QVERIFY(QFileInfo::exists(root + QStringLiteral("/first/Sample: Show/Sample Show - Episode 31.bin")));
#endif
}

// [readd-617] r6 (review G3): the names the add took stay untold (the record, and its snapshot says so) until the engine's
// row confirms the names it has (TorrentBackend::torrentNamesTaken); other names than the record's (a row that did not
// follow) change nothing
void TstBtReadd::namesStayUntoldUntilTheRowTakesThem()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS");
#else
    const Show s(QStringLiteral("rreadd15"), 351);
    QVERIFY(cutAtQuit(s, s.first));
    QVERIFY(leaveAtStart(s));
    Node c(s.profile);
    c.create();
    QVERIFY(c.start(kWaitMs));
    QString err;
    QCOMPARE(c.be->addTorrent({}, s.torrent, s.first, false, {}, &err), s.id);
    QVERIFY2(QTest::qWaitFor([&] { return c.snap(s.id).finished; }, kWaitMs), "the add did not take the files under the new names");
    QVERIFY(settled(c));
    QVERIFY2(c.snap(s.id).namesUntold, "the snapshot does not say the names are untold");
    QVERIFY(s.record().value(QStringLiteral("namesUntold")).toBool());
    // a row that did not follow (it keeps the old names): nothing changes
    c.be->torrentNamesTaken(s.id, {});
    c.be->torrentNamesTaken(s.id, {{0, s.e21}});
    QVERIFY(settled(c));
    QVERIFY2(s.record().value(QStringLiteral("namesUntold")).toBool(), "the names are taken as told though the row has others");
    QVERIFY(c.snap(s.id).namesUntold);
    // the row has them
    c.be->torrentNamesTaken(s.id, namesOf(c.snap(s.id)));
    QVERIFY2(QTest::qWaitFor([&] { return !s.record().value(QStringLiteral("namesUntold")).toBool(); }, kWaitMs), "the record still says the names are untold");
#endif
}

int main(int argc, char **argv)
{
    if (argc >= 5 && std::strcmp(argv[1], "--child") == 0) {   // [readd-617] r4: the kill-point rows
        QCoreApplication app(argc, argv);
        mx::registerMetaTypes();
        return runChild(QString::fromLocal8Bit(argv[2]), QString::fromLocal8Bit(argv[3]), std::strcmp(argv[4], "1") == 0);
    }
    if (argc >= 3 && std::strcmp(argv[1], "--start-child") == 0) {   // [rev-readd-617 r4]
        QCoreApplication app(argc, argv);
        mx::registerMetaTypes();
        return runStartChild(QString::fromLocal8Bit(argv[2]));
    }
    if (argc >= 3 && std::strcmp(argv[1], "--add-child") == 0) {   // [readd-617] r5
        QCoreApplication app(argc, argv);
        mx::registerMetaTypes();
        return runAddChild(QString::fromLocal8Bit(argv[2]));
    }
    QCoreApplication app(argc, argv);
    TstBtReadd tc;
    return QTest::qExec(&tc, argc, argv);
}
#include "tst_bt_readd.moc"
