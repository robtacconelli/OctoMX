// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: a big shared library seeded as torrents (bt/seedLibrary) must not keep downloads from finding
// peers and metadata, at the start of the program and while the library is added (issue #6).
#include "bt_test_util.h"
#include "bt_plugin_impl.h"   // [iss-9] the plugin's counts

#include "mx/background.h"   // [pub-618] what a library seed leaves in the disk cache
#include "mx/durable_file.h"
#include "mx/folder_nets.h"
#include "mx/offline_files.h"
#include "mx/hash_gate.h"

#ifdef MX_HAVE_CORE   // [seedkeep-617] the library as in the program
#include "core/database.h"
#include "core/library.h"
#include "core/rate_limiter.h"   // [seedcopy-618]
#include "mx/simple_settings.h"
#include "mx/types.h"
#endif

#include <atomic>

#if defined(Q_OS_LINUX)
#include <fcntl.h>
#include <unistd.h>
#endif

#include <QtCore/QElapsedTimer>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopeGuard>   // [pub-618]
#include <QtNetwork/QNetworkInterface>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QNetworkDatagram>
#include <QtNetwork/QUdpSocket>

#include <libtorrent/disabled_disk_io.hpp>
#include <libtorrent/ip_filter.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/peer_info.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/write_resume_data.hpp>

using namespace bttest;

namespace {

mx::bt::BtPlugin::Counts countsOf(const Node &n)
{
    return static_cast<const mx::bt::BtPlugin *>(n.plugin.get())->counts();
}

// n small files, every one different
// salt: makes the info hashes this run's own (librarySeedsQuietOnTheLan)
QList<mx::SharedFile> makeLibrary(const QString &dir, int n, const QByteArray &salt = {})
{
    QDir().mkpath(dir);
    QList<mx::SharedFile> out;
    for (int i = 0; i < n; ++i) {
        const QString path = QStringLiteral("%1/file%2.bin").arg(dir).arg(i, 5, 10, QLatin1Char('0'));
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly)) return {};
        f.write(QByteArray(8000, char(i & 0xff)) + QByteArray::number(i) + salt);
        f.close();
        mx::SharedFile s;
        s.path = path;
        s.name = QFileInfo(path).fileName();
        s.size = QFileInfo(path).size();
        out << s;
    }
    return out;
}

// a magnet link of something `seeder` has: how long until its metadata is here (ms, -1: never)
qint64 metadataMs(Node &a, Node &seeder, const QString &id, const QString &dir)
{
    QString err;
    QElapsedTimer t;
    t.start();
    const QString got = a.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1").arg(id), QByteArray(), dir, false, {}, &err);
    if (got != id) return -1;
    a.ctl->addPeer(id, seeder.endpoint());
    if (!QTest::qWaitFor([&] { return a.metadata.contains(id); }, 180000)) return -1;
    return t.elapsed();
}

// [seedkeep-617] the library's list of these files now: size and time from the disk, as Library::sharedFiles() gives them
QList<mx::SharedFile> listedNow(const QStringList &paths)
{
    QList<mx::SharedFile> out;
    for (const QString &p : paths) {
        const QFileInfo fi(p);
        mx::SharedFile s;
        s.path = p;
        s.name = fi.fileName();
        s.size = fi.size();
        s.mtime = fi.lastModified();
        out << s;
    }
    return out;
}

// [seedkeep-617] what a library seed keeps in the profile: its record, its .torrent and its resume data, all there
bool recordsThere(const Node &n, const QString &id)
{
    const QString base = n.profile + QStringLiteral("/bt/torrents/") + id;
    return QFileInfo::exists(base + QStringLiteral(".json")) && QFileInfo::exists(base + QStringLiteral(".torrent"))
           && QFileInfo::exists(base + QStringLiteral(".fastresume"));
}
bool recordsGone(const Node &n, const QString &id)
{
    const QString base = n.profile + QStringLiteral("/bt/torrents/") + id;
    return !QFileInfo::exists(base + QStringLiteral(".json")) && !QFileInfo::exists(base + QStringLiteral(".torrent"))
           && !QFileInfo::exists(base + QStringLiteral(".fastresume"));
}

// [seedkeep-617] libtorrent's check of a whole library seed when it is back ("(checked again)"): a reading of the file
std::atomic<int> g_checkedAgain{0};
QtMessageHandler g_prevHandler = nullptr;
void checkHandler(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (msg.contains(QLatin1String("(checked again)")))
        ++g_checkedAgain;
    if (g_prevHandler)
        g_prevHandler(type, ctx, msg);
}
struct CheckWatch {
    CheckWatch()
    {
        g_checkedAgain = 0;
        g_prevHandler = qInstallMessageHandler(checkHandler);
    }
    ~CheckWatch() { qInstallMessageHandler(g_prevHandler); }
};

// [seedkeep-617] the library as the plugin sees it: only the folders switched off
class NetsLibrary : public mx::LibraryAccess {
public:
    mx::FolderNets nets;
    QList<mx::SharedFile> sharedFiles() const override { return {}; }
    bool findByHash(const mx::FileHashes &, mx::SharedFile *) const override { return false; }
    QByteArray read(const mx::FileHashes &, qint64, qint64) override { return {}; }
    QList<QByteArray> ed2kPartHashes(const mx::FileHashes &) const override { return {}; }
    mx::FolderNets folderNets() const override { return nets; }
};

// [seedkeep-617] two files of a season in a shared folder, seeded as torrents by `a` (started): their ids by file
bool seedSeason(Node &a, const QStringList &files, QStringList *ids)
{
    a.plugin->setSharedFiles(listedNow(files));
    if (!QTest::qWaitFor([&] { return a.seeded.size() == files.size(); }, 30000))
        return false;
    for (const QString &f : files)
        *ids << a.seeded.value(QFileInfo(f).canonicalFilePath());
    if (ids->contains(QString()))
        return false;
    return QTest::qWaitFor([&] {
        for (const QString &id : std::as_const(*ids))
            if (!a.snap(id).finished || a.snap(id).paused || !recordsThere(a, id)) return false;
        return true;
    }, 10000);
}

bool moveAll(const QStringList &from, const QStringList &to)
{
    for (int i = 0; i < from.size(); ++i)
        if (!QFile::rename(from.at(i), to.at(i))) return false;
    return true;
}

} // namespace

class TstBtLibrary : public QObject {
    Q_OBJECT
private slots:
    void downloadsFindPeersWhileALibraryIsSeeded();
    void changedLibraryFileIsNeverWrittenTo();
    void hashingKeepsToTheLibrarysGate();
    void uploadsAreCountedOverRestarts();
    void refusedPortIsReplaced();
    void magnetLinkAsksTheDhtFirst();
    void addingALibraryDoesNotGoThroughItPerFile();
    void libraryComesAfterTheStart();
    void restoredSeedsAreToldAndShown();   // [pubview] B2 and the Published column's BitTorrent entry
    void thirtySeedsAllRunWithTheDefaults();
    void librarySeedsRunOutsideTheQueue();
    void librarySeedsQuietOnTheLan();
    void offlineLibrarySeedKept();   // [iss-47] round 2, audit B6
    // [seedkeep-617] a file away below a shared folder that is there (the library's awayFiles(), told as offline)
    void awaySeedKeptAndBack();
    void awaySeedBackChanged();
    void awaySeedBackSameHashes();   // [hashkeep-618]
    void awaySeedDropped();
    void awaySeedSilentAtStart();
    void awaySeedCopyListed();
    // [rev-seedkeep-617] review rows
    void revAwayAtNextStart();
    void revAwayThroughLink();
    void revBackChangedNothingListed();
    void revMovedWithinShares();
    void rev2CopyAcrossCycles();   // [rev2-seedkeep-617]
    // [seedcopy-618] the same file at two shared places (one torrent), one of them going and coming
    void copyStaysUploadsGoOn();
    void copyAwayTorrentGoesToCopy();
    void copyAwayAtNextStart();
    void copyAwayBackChanged();
    void copyChangedSinceReadIsReadAgain();
    void copyStayingUnsharedWhileAway();
    void copyStayingGoesWhileAway();
    void copyUnsharedPlaceGoes();
    void revCopyChangedSameTimeNotServed();   // [rev-seedcopy-618]
    void librarySeedLeavesNoDiskCache();      // [pub-618] issue 78
};

void TstBtLibrary::downloadsFindPeersWhileALibraryIsSeeded()
{
    const int n = qEnvironmentVariableIntValue("MX_BT_LIBRARY_FILES") > 0 ? qEnvironmentVariableIntValue("MX_BT_LIBRARY_FILES") : 400;
    const QString root = freshDir(QStringLiteral("library"));
    Node s(root + QStringLiteral("/s"));
    s.create();
    QVERIFY(s.start());
    QStringList ids;
    for (int i = 0; i < 3; ++i) {
        const QString f = QStringLiteral("%1/s-files/movie%2.bin").arg(root).arg(i);
        makeFile(f, 300000 + i, quint32(100 + i));
        QString err;
        QVERIFY2(s.be->seedLocalFile(f, &err), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return s.seeded.contains(QFileInfo(f).canonicalFilePath()); }, 20000));
        ids << s.seeded.value(QFileInfo(f).canonicalFilePath());
    }

    const QList<mx::SharedFile> lib = makeLibrary(root + QStringLiteral("/lib"), n);
    QCOMPARE(int(lib.size()), n);
    qint64 whileAdding = -1;
    {
        Node a(root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        QVERIFY(a.start());
        a.plugin->setSharedFiles(lib);
        QTest::qWait(300);
        whileAdding = metadataMs(a, s, ids.at(0), root + QStringLiteral("/dl0"));
        QElapsedTimer t;
        t.start();
        QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() >= n; }, 600000));
        qInfo("%d library files: all seeded after %lld ms more", n, static_cast<long long>(t.elapsed()));
        a.plugin->stop();
        t.restart();
        a.destroy();
        qInfo("closed in %lld ms", static_cast<long long>(t.elapsed()));
    }
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    QElapsedTimer t;
    t.start();
    a.create();
    qInfo("restart: init %lld ms", static_cast<long long>(t.elapsed()));
    a.plugin->start();
    const qint64 atStart = metadataMs(a, s, ids.at(1), root + QStringLiteral("/dl1"));
    QTest::qWait(3000);
    const qint64 later = metadataMs(a, s, ids.at(2), root + QStringLiteral("/dl2"));
    qInfo("metadata of a magnet link: %lld ms while the library is added, %lld ms right after a start, %lld ms a little later",
          static_cast<long long>(whileAdding), static_cast<long long>(atStart), static_cast<long long>(later));
    QVERIFY(whileAdding >= 0 && whileAdding < 15000);
    QVERIFY(atStart >= 0 && atStart < 15000);
    QVERIFY(later >= 0 && later < 15000);
}

// A library file that changed after it was hashed is not a seed any more: the old content must not come
// back from other people over it, the torrent goes
void TstBtLibrary::changedLibraryFileIsNeverWrittenTo()
{
    const QString root = freshDir(QStringLiteral("changed"));
    const QString mine = root + QStringLiteral("/lib/notes.bin"), other = root + QStringLiteral("/other/notes.bin");
    makeFile(mine, 2000000, 9);
    makeFile(other, 2000000, 9);
    QString err, id;
    Node s(root + QStringLiteral("/s"));
    s.create();
    QVERIFY(s.start());
    QVERIFY2(s.be->seedLocalFile(other, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !s.seeded.isEmpty(); }, 20000));
    id = s.seeded.begin().value();
    {
        Node a(root + QStringLiteral("/a"));
        a.create();
        QVERIFY(a.start());
        QVERIFY2(a.be->seedLocalFile(mine, &err), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() == 1; }, 20000));
        QCOMPARE(a.seeded.begin().value(), id);
        a.plugin->stop();
    }
    makeFile(mine, 1500000, 10);   // the user's new version
    const QByteArray sha = sha1File(mine);
    Node a(root + QStringLiteral("/a"));
    a.create();
    a.plugin->start();
    a.ctl->addPeer(id, s.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(id); }, 30000));
    QTest::qWait(500);
    QCOMPARE(sha1File(mine), sha);
}

// The shared files are read to make torrents of them under the gate of the library's own hashing: they
// wait for its pause and until it has read all of its own, and go on (slower) while downloads run
void TstBtLibrary::hashingKeepsToTheLibrarysGate()
{
    struct Lib : mx::LibraryAccess {
        std::shared_ptr<mx::HashGate> gate = std::make_shared<mx::HashGate>();
        QList<mx::SharedFile> sharedFiles() const override { return {}; }
        bool findByHash(const mx::FileHashes &, mx::SharedFile *) const override { return false; }
        QByteArray read(const mx::FileHashes &, qint64, qint64) override { return {}; }
        QList<QByteArray> ed2kPartHashes(const mx::FileHashes &) const override { return {}; }
        std::shared_ptr<mx::HashGate> hashGate() const override { return gate; }
    } lib;
    const QString root = freshDir(QStringLiteral("gate"));
    const QList<mx::SharedFile> files = makeLibrary(root + QStringLiteral("/lib"), 12);
    lib.gate->setLoad(mx::HashGate::Load::Downloads);
    lib.gate->setPaused(true);
    {
        Node a(root + QStringLiteral("/a"));
        a.library = &lib;
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        a.plugin->setSharedFiles(files.mid(0, 4));
        QTest::qWait(1000);
        QCOMPARE(a.seeded.size(), 0);
        lib.gate->setPaused(false);   // downloads still run
        QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() == 4; }, 20000));
        lib.gate->setBulkJobs(3);     // the library hashes
        a.plugin->setSharedFiles(files.mid(0, 8));
        QTest::qWait(1000);
        QCOMPARE(a.seeded.size(), 4);
        lib.gate->setBulkJobs(0);
        QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() == 8; }, 20000));
        lib.gate->setPaused(true);
        a.plugin->setSharedFiles(files);
        QTest::qWait(300);
    }   // closing does not wait for a paused file (else this test never ends)
}

// What a shared file uploaded is kept without resume data for every seed: over a clean end, after a crash
// that took the seed's record, and not counted twice when it is removed and seeded again
void TstBtLibrary::uploadsAreCountedOverRestarts()
{
    const QString root = freshDir(QStringLiteral("uploads"));
    const QString src = root + QStringLiteral("/lib/movie.bin");
    makeFile(src, 1500000, 12);
    const QString rec = root + QStringLiteral("/a/bt/torrents/");
    QString id, err;
    qint64 sent = 0;
    auto seed = [&](Node &a) {
        a.seeded.clear();
        return a.be->seedLocalFile(src, &err) && QTest::qWaitFor([&] { return !a.seeded.isEmpty(); }, 20000);
    };
    {
        Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"));
        a.create();
        b.create();
        QVERIFY(a.start() && b.start());
        QVERIFY(seed(a));
        id = a.seeded.begin().value();
        QVERIFY(metadataMs(b, a, id, root + QStringLiteral("/dl")) >= 0);
        QVERIFY(QTest::qWaitFor([&] { return b.snap(id).finished; }, 30000));
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).uploadedBytes >= 1500000; }, 10000));
        QTest::qWait(1500);
        sent = a.snap(id).uploadedBytes;
        a.plugin->stop();
    }
    {
        Node a(root + QStringLiteral("/a"));
        a.create();
        QCOMPARE(a.snap(id).uploadedBytes, sent);
        QCOMPARE(a.snap(id).uploadedSession, qint64(0));
    }
    QFile f(rec + id + QStringLiteral(".json"));   // as a power cut leaves a file written without a sync
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.close();
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QVERIFY(!a.be->torrents().contains(id));
    QVERIFY(seed(a));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).uploadedBytes == sent; }, 5000));
    QCOMPARE(a.snap(id).uploadedSession, qint64(0));
    // removed: whoever is told keeps the count, the next one starts at 0
    a.be->removeTorrent(id, false);
    QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(id); }, 10000));
    QVERIFY(seed(a));
    QTest::qWait(1500);
    QCOMPARE(a.snap(id).uploadedBytes, qint64(0));
}

// The system refuses the port (Windows: the ranges Hyper-V and WSL reserve; here: a port below 1024):
// libtorrent gives up listening for good, which leaves no DHT and no tracker announces until the next
// start. The plugin listens on another port instead.
void TstBtLibrary::refusedPortIsReplaced()
{
    int refused = 0;
    for (int p = 81; p < 100 && !refused; ++p) {
        QTcpServer probe;
        if (!probe.listen(QHostAddress::LocalHost, quint16(p)) && probe.serverError() == QAbstractSocket::SocketAccessError)
            refused = p;
    }
    if (!refused)
        QSKIP("this system lets everybody listen on every port");
    Node s(freshDir(QStringLiteral("refused")) + QStringLiteral("/s"));
    s.create();
    s.settings.setValue(QString(mx::keys::bt::ListenPort), refused);
    QStringList log;
    connect(s.plugin.get(), &mx::NetworkPlugin::logMessage, this, [&](const QString &t) { log << t; });
    QVERIFY(s.start(20000));
    QVERIFY(s.plugin->status().listenPort >= 1024);
    QVERIFY2(!log.filter(QStringLiteral("cannot listen on port %1").arg(refused)).isEmpty(), qPrintable(log.join(QLatin1Char('\n'))));
}

// A magnet link without trackers has only the DHT to find its metadata. libtorrent asks the DHT for one
// torrent after the other, 15 minutes for all of them: behind a library of seeds a new link waited for many
// minutes. Needs a network address with a route (a DHT node does not run on 127.0.0.1) and answers on it, so
// only by hand: MX_BT_TEST_DHT=1. Nothing leaves this machine.
void TstBtLibrary::magnetLinkAsksTheDhtFirst()
{
    if (!qEnvironmentVariableIntValue("MX_BT_TEST_DHT"))
        QSKIP("set MX_BT_TEST_DHT=1 (a private DHT on this machine's own network address)");
    QString lan;
    for (const QHostAddress &a : QNetworkInterface::allAddresses())
        if (lan.isEmpty() && a.protocol() == QAbstractSocket::IPv4Protocol && !a.isLoopback() && !a.isLinkLocal())
            lan = a.toString();
    QVERIFY(!lan.isEmpty());
    lt::session_params sp;   // the one other DHT node
    sp.settings.set_str(lt::settings_pack::listen_interfaces, (lan + QStringLiteral(":0")).toStdString());
    sp.settings.set_str(lt::settings_pack::dht_bootstrap_nodes, "");
    sp.settings.set_bool(lt::settings_pack::enable_upnp, false);
    sp.settings.set_bool(lt::settings_pack::enable_natpmp, false);
    sp.settings.set_bool(lt::settings_pack::enable_lsd, false);
    lt::session router(std::move(sp));
    QVERIFY(QTest::qWaitFor([&] { return router.listen_port() > 0; }, 10000));
    const QString node = QStringLiteral("%1:%2").arg(lan).arg(router.listen_port());
    auto onDht = [&](Node &n) {
        n.settings.setValue(QString(mx::keys::connection::BindInterface), lan);
        n.settings.setValue(QString(mx::keys::bt::Dht), true);
        n.settings.setValue(QString(mx::keys::bt::DhtBootstrapNodes), QStringList{node});
    };

    const int n = qEnvironmentVariableIntValue("MX_BT_LIBRARY_FILES") > 0 ? qEnvironmentVariableIntValue("MX_BT_LIBRARY_FILES") : 400;
    const QString root = freshDir(QStringLiteral("dht"));
    const QString src = root + QStringLiteral("/s-files/movie.bin");
    makeFile(src, 300000, 5);
    Node s(root + QStringLiteral("/s")), a(root + QStringLiteral("/a"));
    s.create();
    onDht(s);
    QVERIFY(s.start());
    QString err;
    QVERIFY2(s.be->seedLocalFile(src, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !s.seeded.isEmpty(); }, 20000));
    const QString id = s.seeded.begin().value();

    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    onDht(a);
    QVERIFY(a.start());
    a.plugin->setSharedFiles(makeLibrary(root + QStringLiteral("/lib"), n));
    QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() >= n; }, 60000));
    QVERIFY(QTest::qWaitFor([&] { return a.plugin->status().peers > 0 && s.plugin->status().peers > 0; }, 30000));
    QTest::qWait(3000);
    s.be->reannounce(id);
    QTest::qWait(1000);
    QElapsedTimer t;
    t.start();
    QCOMPARE(a.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1").arg(id), QByteArray(), root + QStringLiteral("/dl"), false, {}, &err), id);
    const bool ok = QTest::qWaitFor([&] { return a.metadata.contains(id); }, 60000);
    qInfo("%d library seeds: metadata of a magnet link through the DHT after %lld ms", n, static_cast<long long>(t.elapsed()));
    QVERIFY(ok);
}

// [iss-9] Adding N shared files as torrents: every file is read once, and the index of the seeded files is
// gone through once per shared list, with a few lookups per file, never once per file (a list of every
// seeded id for every new torrent made the adding cost N * N: 45,000 entries here)
void TstBtLibrary::addingALibraryDoesNotGoThroughItPerFile()
{
    const int n = 300;
    const QString root = freshDir(QStringLiteral("linear"));
    const QList<mx::SharedFile> lib = makeLibrary(root + QStringLiteral("/lib"), n);
    QCOMPARE(int(lib.size()), n);
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    a.plugin->setSharedFiles(lib);
    QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() >= n; }, 120000));
    a.plugin->setSharedFiles(lib);   // the next list: nothing is read again
    QTest::qWait(300);
    const mx::bt::BtPlugin::Counts c = countsOf(a);
    qInfo("%d files: %d read, %lld entries of the seeded-file index looked at", n, c.seedHashes, static_cast<long long>(c.seedIndexSteps));
    QCOMPARE(c.seedHashes, n);
    QVERIFY2(c.seedIndexSteps <= 10 * n, qPrintable(QString::number(c.seedIndexSteps)));
    QCOMPARE(a.be->torrents().size(), n);
    // idle: the alerts come ten times a second, and each time only torrents with piece events are looked at
    // (every torrent each time: 20 * n here)
    const qint64 before = countsOf(a).pieceFlushSteps;
    QTest::qWait(2000);
    const qint64 idle = countsOf(a).pieceFlushSteps - before;
    qInfo("idle for 2 s: %lld torrents looked at for piece events", static_cast<long long>(idle));
    QVERIFY2(idle < n, qPrintable(QString::number(idle)));
}

// [iss-9] After a restart the library seeds are not part of init(): it hands the user's own torrents to
// libtorrent and returns; the library seeds are in torrents() at once (with what they uploaded) and come to
// libtorrent afterwards. Nothing is read again, a file unshared meanwhile goes, and a close in the middle
// loses nothing
void TstBtLibrary::libraryComesAfterTheStart()
{
    const int n = 150;   // three batches
    const QString root = freshDir(QStringLiteral("after"));
    const QList<mx::SharedFile> lib = makeLibrary(root + QStringLiteral("/lib"), n);
    const QString mine = root + QStringLiteral("/dl/notes.bin");
    makeFile(mine, 200000, 3);
    const QByteArray torrent = makeTorrent(mine, 16384);
    QString err, own;
    QHash<QString, QString> seeded;
    {
        Node a(root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        QVERIFY(a.start());
        own = a.be->addTorrent(QString(), torrent, root + QStringLiteral("/dl"), false, {}, &err);
        QVERIFY2(!own.isEmpty(), qPrintable(err));
        a.plugin->setSharedFiles(lib);
        QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() >= n; }, 120000));
        QVERIFY(QTest::qWaitFor([&] { return a.snap(own).finished; }, 30000));
        seeded = a.seeded;
        a.plugin->stop();
    }
    const QString first = lib.first().path, firstId = seeded.value(QFileInfo(first).canonicalFilePath());
    QVERIFY(!firstId.isEmpty());
    auto ids = [](const Node &x) {
        const QStringList l = x.be->torrents();
        return QSet<QString>(l.cbegin(), l.cend());
    };
    QSet<QString> all(seeded.cbegin(), seeded.cend());
    all.insert(own);
    {
        Node b(root + QStringLiteral("/a"));
        b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        b.create();
        QCOMPARE(countsOf(b).addedInInit, 1);   // the user's torrent only; was 1 + n
        QCOMPARE(ids(b), all);                  // every one of them is known at once
        QVERIFY(b.snap(own).hasMetadata);
        b.plugin->setSharedFiles(lib);          // the library's first list comes before they are all there
        QVERIFY(b.start());
        QVERIFY(QTest::qWaitFor([&] { return countsOf(b).libraryArrived == n; }, 60000));
        QCOMPARE(ids(b), all);
        QCOMPARE(countsOf(b).seedHashes, 0);
        QVERIFY(b.snap(firstId).hasMetadata);
        QFile f(first);   // its piece hash, from libtorrent's own copy
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(b.be->pieceHash(firstId, 0), QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha1));
        b.plugin->stop();
    }
    {   // closed at once: what did not come yet is still there the next time
        Node c(root + QStringLiteral("/a"));
        c.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        c.create();
        c.plugin->start();
    }
    Node d(root + QStringLiteral("/a"));
    d.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    d.create();
    QCOMPARE(ids(d), all);
    d.plugin->setSharedFiles(lib.mid(1));   // the first file is not shared any more: it goes, also before it came
    QVERIFY(d.start());
    QVERIFY(QTest::qWaitFor([&] { return d.removed.contains(firstId); }, 30000));
    QVERIFY(QTest::qWaitFor([&] { return countsOf(d).libraryArrived >= n - 1; }, 60000));
    QTest::qWait(500);
    all.remove(firstId);
    QCOMPARE(ids(d), all);
    QCOMPARE(countsOf(d).seedHashes, 0);
    QVERIFY(!QFile::exists(root + QStringLiteral("/a/bt/torrents/") + firstId + QStringLiteral(".json")));
}

// [pubview] after a restart every library seed of the earlier run is told to the engine (seedRestored: its set of
// library seeds, so a finished download's BitTorrent mark survives the restart, B2), and Shared Files tells a
// library seed from the user's own torrent: with the DHT off and no tracker neither is "confirmed" or "sent"; a
// library seed is in the list only OctoMX users know of, the own torrent's state is not known; a file that is not
// shared is not known either
void TstBtLibrary::restoredSeedsAreToldAndShown()
{
    using mx::PublishReason;
    using mx::PublishState;
    const QString root = freshDir(QStringLiteral("restored"));
    const QList<mx::SharedFile> lib = makeLibrary(root + QStringLiteral("/lib"), 3);
    const QString mine = root + QStringLiteral("/dl/notes.bin");
    makeFile(mine, 200000, 4);
    const QByteArray torrent = makeTorrent(mine, 16384);
    QString err, own;
    QHash<QString, QString> seeded;
    {
        Node a(root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        QVERIFY(a.start());
        own = a.be->addTorrent(QString(), torrent, root + QStringLiteral("/dl"), false, {}, &err);
        QVERIFY2(!own.isEmpty(), qPrintable(err));
        a.plugin->setSharedFiles(lib);
        QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() >= 3; }, 60000));
        QVERIFY(QTest::qWaitFor([&] { return a.snap(own).finished; }, 30000));
        seeded = a.seeded;
        a.plugin->stop();
    }
    Node b(root + QStringLiteral("/a"));
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    static_cast<mx::bt::BtPlugin *>(b.plugin.get())->setOwnIndexAgeForTests(0);
    QHash<QString, QString> restored;
    QObject::connect(b.ev, &mx::BitTorrentEvents::seedRestored, b.ev,
                     [&](const QString &path, const QString &id) { restored.insert(path, id); });
    mx::SharedFile mineFile;
    mineFile.path = mine;
    mineFile.name = QFileInfo(mine).fileName();
    mineFile.size = QFileInfo(mine).size();
    QList<mx::SharedFile> shared = lib;
    shared << mineFile;
    b.plugin->setSharedFiles(shared);
    QVERIFY(b.start());
    QVERIFY(QTest::qWaitFor([&] { return restored.size() >= 3; }, 60000));
    QTest::qWait(300);
    QCOMPARE(restored.size(), 3);   // the library seeds, not the user's own torrent
    for (auto it = seeded.cbegin(); it != seeded.cend(); ++it)
        QCOMPARE(restored.value(it.key()), it.value());
    for (const mx::SharedFile &f : lib) {
        QTRY_COMPARE_WITH_TIMEOUT(b.plugin->publishInfo(f).state, PublishState::InOurList, 20000);
        QCOMPARE(b.plugin->publishInfo(f).reason, PublishReason::BtLibrarySeed);
    }
    QTRY_COMPARE_WITH_TIMEOUT(b.plugin->publishInfo(mineFile).reason, PublishReason::BtOwnTorrent, 20000);
    // [pubview] part 4: the user's own torrent seeds in the session without a tracker reply or DHT nodes: whoever
    // has its hash connects, so it is in the list ("seeding, no announce answered yet"), as Transfers shows it
    QTRY_COMPARE_WITH_TIMEOUT(b.plugin->publishInfo(mineFile).state, PublishState::InOurList, 20000);
    mx::SharedFile other = mineFile;
    other.path = root + QStringLiteral("/elsewhere.bin");
    QCOMPARE(b.plugin->publishInfo(other).state, PublishState::NotKnown);
    QCOMPARE(b.plugin->publishInfo(other).reason, PublishReason::None);
    // paused by the user: not seeding, said so
    b.be->pauseTorrent(own);
    QTRY_COMPARE_WITH_TIMEOUT(b.plugin->publishInfo(mineFile).reason, PublishReason::BtTorrentPaused, 20000);
    QCOMPARE(b.plugin->publishInfo(mineFile).state, PublishState::NotPossible);
    b.plugin->stop();
}

// [bt-defaults] issue #46: people seed 30 to 50 of their own torrents at once. With the defaults
// (bt/maxActiveSeeds 50, bt/maxUploads 40) 30 seeding torrents that each have a downloader all run, and every
// downloader is unchoked at the same time. Up to 6.00 (10 and 16) only 10 ran: a queued torrent takes no
// peers, and a running one that uploads more than 2 KiB/s counts against the limit for as long as it does
// (dont_count_slow_torrents), so the downloader here keeps each torrent at about 8 KiB/s. The torrents are the
// user's own (added with their data, auto-managed): shared files offered as torrents are not in the queue
// (librarySeedsRunOutsideTheQueue)
void TstBtLibrary::thirtySeedsAllRunWithTheDefaults()
{
    const int n = 30;
    const QString root = freshDir(QStringLiteral("thirty"));
    Node s(root + QStringLiteral("/s"));
    s.create();
    QVERIFY(s.start());
    QStringList ids;
    for (int i = 0; i < n; ++i) {
        const QString f = QStringLiteral("%1/files/seed%2.bin").arg(root).arg(i, 2, 10, QLatin1Char('0'));
        makeFile(f, 2 * 1024 * 1024, quint32(500 + i));
        // on the disk before it is added: the first resume data of a torrent added with its data syncs its files
        // ([safe-1]), and 60 MiB just written made that wait minutes on a busy disk (a full ctest beside other builds)
        QVERIFY(mx::durable::syncPath(f));
        QString err;
        const QString id = s.be->addTorrent(QString(), makeTorrent(f, 0), root + QStringLiteral("/files"), false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        ids << id;
    }
    QElapsedTimer added;
    added.start();
    QVERIFY(QTest::qWaitFor([&] { for (const QString &id : std::as_const(ids)) if (!s.snap(id).finished) return false; return true; }, 120000));
    qInfo("%d torrents checked and finished %lld ms after the last was added", n, added.elapsed());

    // one downloader of all 30 (plain libtorrent, data not kept), limited so that no torrent finishes in the test
    lt::settings_pack p;
    p.set_str(lt::settings_pack::listen_interfaces, "127.0.0.1:0");
    p.set_bool(lt::settings_pack::enable_dht, false);
    p.set_bool(lt::settings_pack::enable_lsd, false);
    p.set_bool(lt::settings_pack::enable_upnp, false);
    p.set_bool(lt::settings_pack::enable_natpmp, false);
    p.set_bool(lt::settings_pack::disable_hash_checks, true);
    p.set_int(lt::settings_pack::download_rate_limit, n * 8 * 1024);
    p.set_int(lt::settings_pack::active_downloads, -1);
    p.set_int(lt::settings_pack::active_limit, -1);
    lt::session_params sp(p);
    sp.disk_io_constructor = lt::disabled_disk_io_constructor;
    lt::session leecher(std::move(sp));
    lt::ip_filter all;   // 127.0.0.1 in the global class: the download limit holds on the loopback
    all.add_rule(lt::make_address("0.0.0.0"), lt::make_address("255.255.255.255"),
                 1u << static_cast<std::uint32_t>(lt::session::global_peer_class_id));
    leecher.set_peer_class_filter(all);
    const lt::tcp::endpoint seedEp(lt::make_address("127.0.0.1"), std::uint16_t(s.plugin->status().listenPort));
    QList<lt::torrent_handle> handles;
    for (const QString &id : std::as_const(ids)) {
        lt::add_torrent_params atp = lt::parse_magnet_uri(QStringLiteral("magnet:?xt=urn:btih:%1").arg(id).toStdString());
        atp.save_path = (root + QStringLiteral("/leech")).toStdString();
        lt::torrent_handle h = leecher.add_torrent(std::move(atp));
        h.connect_peer(seedEp);
        handles << h;
    }
    int seeding = 0, unchoked = 0;
    auto look = [&] {
        seeding = 0;
        unchoked = 0;
        for (const QString &id : std::as_const(ids))
            if (s.snap(id).state == mx::TransferState::Seeding)
                ++seeding;
        for (const lt::torrent_handle &h : std::as_const(handles)) {
            std::vector<lt::peer_info> peers;
            h.get_peer_info(peers);
            for (const lt::peer_info &pi : peers)
                if (pi.remote_endpoint() == seedEp && !(pi.flags & (lt::peer_info::connecting | lt::peer_info::handshake))
                    && !(pi.flags & lt::peer_info::remote_choked))
                    ++unchoked;
        }
        return seeding == n && unchoked == n;
    };
    const bool together = QTest::qWaitFor(look, 90000);
    qInfo("%d torrents seeding, %d downloaders unchoked at the same time", seeding, unchoked);
    QVERIFY2(together, qPrintable(QStringLiteral("seeding %1 of %2, unchoked %3").arg(seeding).arg(n).arg(unchoked)));
    // and they stay so: no torrent is queued again while its downloader takes data
    QTest::qWait(3000);
    look();
    QCOMPARE(seeding, n);
}

// [bt-defaults] issue #46: shared files offered as torrents (bt/seedLibrary) are not in libtorrent's queue. In it
// they counted against active_limit (500) with the user's torrents, and a queued one refuses every peer: with
// about 1,200 of them most were never reachable. Here no seed may run in the queue at all (Active seeds 0): the
// user's own finished torrent waits, every shared file seeds, also after a restart (when the resume data of 6.00
// says auto-managed or queued, see Worker::restore), and after a pause and resume by the user
void TstBtLibrary::librarySeedsRunOutsideTheQueue()
{
    const int n = 40;
    const QString root = freshDir(QStringLiteral("outside"));
    const QList<mx::SharedFile> lib = makeLibrary(root + QStringLiteral("/lib"), n);
    QCOMPARE(int(lib.size()), n);
    const QString mine = root + QStringLiteral("/dl/mine.bin");
    makeFile(mine, 300000, 11);
    QString own;
    QHash<QString, QString> seeded;
    auto running = [](const Node &x, const QList<QString> &ids) {
        int r = 0;
        for (const QString &id : ids)
            r += x.snap(id).state == mx::TransferState::Seeding;
        return r;
    };
    for (int round = 0; round < 2; ++round) {   // the second time from what the first one saved
        Node a(root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.settings.setValue(QString(mx::keys::bt::MaxActiveSeeds), 0);
        a.create();
        QVERIFY(a.start());
        if (round == 0) {
            QString err;
            own = a.be->addTorrent(QString(), makeTorrent(mine, 0), root + QStringLiteral("/dl"), false, {}, &err);
            QVERIFY2(!own.isEmpty(), qPrintable(err));
        }
        a.plugin->setSharedFiles(lib);
        if (round == 0) {
            QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() >= n; }, 120000));
            seeded = a.seeded;
        }
        const QList<QString> ids = seeded.values();
        QVERIFY(QTest::qWaitFor([&] { return a.snap(own).finished && running(a, ids) == n; }, 60000));
        QTest::qWait(3000);   // libtorrent's queue has looked at them (at once when a torrent is added or finishes)
        QCOMPARE(running(a, ids), n);
        QVERIFY2(a.snap(own).state != mx::TransferState::Seeding, qPrintable(a.snap(own).statusText));   // the user's: queued
        if (round == 1) {   // paused and resumed by the user: it runs again, still outside the queue
            const QString one = ids.first();
            a.be->setSeedingPaused(one, true);
            QVERIFY(QTest::qWaitFor([&] { return a.snap(one).state != mx::TransferState::Seeding; }, 10000));
            a.be->setSeedingPaused(one, false);
            QVERIFY(QTest::qWaitFor([&] { return a.snap(one).state == mx::TransferState::Seeding; }, 10000));
            QTest::qWait(3000);
            QCOMPARE(a.snap(one).state, mx::TransferState::Seeding);
        }
        a.plugin->stop();
    }
}

// [bt-2] Local Service Discovery: a shared file offered as a torrent is not announced on the LAN (5,000 of them sent
// 17 multicast packets a second to every machine of the LAN), the user's own torrents are. What the session sends
// to the LSD group is counted here on the loopback (the seed is bound to 127.0.0.1, its announces go out there);
// the announces of a torrent that starts come first, about one a second with 300 torrents (libtorrent's interval:
// 5 minutes divided by the number of torrents). A LAN peer that downloads a shared file still finds the seed:
// its own announce reaches the seed's session, which connects to it. After a restart the same holds for seeds
// saved without the flag (6.00 and older).
// [bt-3] Both halves need multicast that comes back on the loopback: checked first, by one datagram to the LSD
// group; where it does not come back the test is skipped and says what was not proven (a count of 0 would prove
// nothing there). The LAN peer's announce is sent by the test from 127.0.0.1, in the form libtorrent's lsd.cpp
// sends (render_lsd_packet): with the peer's own LSD at 127.0.0.2 the macOS runner never got the file (most
// likely the source address: the seed connects to the address an announce comes from, and macOS need not send
// from the address given as the multicast interface, 127.0.0.2, but from the first one of lo0, 127.0.0.1)
void TstBtLibrary::librarySeedsQuietOnTheLan()
{
    QNetworkInterface lo;
    for (const QNetworkInterface &i : QNetworkInterface::allInterfaces())
        if (i.flags() & QNetworkInterface::IsLoopBack) lo = i;
    const QHostAddress lsdGroup(QStringLiteral("239.192.152.143"));
    QUdpSocket group;
    QVERIFY(group.bind(QHostAddress::AnyIPv4, 6771, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint));
    QVERIFY(group.joinMulticastGroup(lsdGroup, lo));
    QUdpSocket out;   // what a LAN peer sends, from 127.0.0.1
    QVERIFY(out.bind(QHostAddress::LocalHost, 0));
    out.setMulticastInterface(lo);
    out.setSocketOption(QAbstractSocket::MulticastLoopbackOption, 1);
    {
        const QByteArray probe = QByteArrayLiteral("OctoMX multicast probe ") + QByteArray::number(QRandomGenerator::global()->generate64(), 16);
        bool back = false;
        if (out.writeDatagram(probe, lsdGroup, 6771) == probe.size())
            back = QTest::qWaitFor([&] {
                while (group.hasPendingDatagrams())
                    if (group.receiveDatagram().data() == probe) return true;
                return false;
            }, 3000);
        if (!back)
            QSKIP("multicast on the loopback does not come back on this machine (a datagram to 239.192.152.143:6771 "
                  "was not received in 3 s): not proven here that shared files are not announced on the LAN, nor "
                  "that a LAN peer still finds their seed");
    }
    // Loopback multicast is shared by the whole machine: another program that seeds the same torrents (this test in
    // another build or ctest at the same time) would answer the LAN peer's announce too, and the peer keeps one
    // connection from 127.0.0.1: measured, the other test's seed connected to this test's peer in the same
    // millisecond and was refused only because it came second. So this run's files, and their info hashes, are
    // its own; the announces are counted by the seed's port, and the file must come from this seed (below)
    const QByteArray salt = QByteArray::number(QRandomGenerator::global()->generate64(), 16);
    const int n = 300;
    const QString root = freshDir(QStringLiteral("lsd"));
    const QList<mx::SharedFile> lib = makeLibrary(root + QStringLiteral("/lib"), n, salt);
    QCOMPARE(int(lib.size()), n);
    const QString mine = root + QStringLiteral("/dl/mine.bin");
    makeFile(mine, 300000, quint32(QRandomGenerator::global()->generate()));
    QHash<QString, int> heard;   // info hash -> announces of the seed
    int seedPort = 0;
    auto listen = [&] {
        while (group.hasPendingDatagrams()) {
            const QByteArray d = group.receiveDatagram().data();
            const QRegularExpressionMatch port = QRegularExpression(QStringLiteral("Port: (\\d+)")).match(QString::fromLatin1(d));
            if (!port.hasMatch() || port.captured(1).toInt() != seedPort) continue;
            auto it = QRegularExpression(QStringLiteral("Infohash: ([0-9a-fA-F]{40})")).globalMatch(QString::fromLatin1(d));
            while (it.hasNext()) heard[it.next().captured(1).toLower()]++;
        }
    };
    QString own;
    QHash<QString, QString> seeded;
    for (int round = 0; round < 2; ++round) {   // the second time from what the first one saved, without the flag
        heard.clear();
        Node a(root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        a.settings.setValue(QString(mx::keys::bt::Lsd), true);
        QVERIFY(a.start());
        seedPort = a.plugin->status().listenPort;
        if (round == 0) {
            QString err;
            own = a.be->addTorrent(QString(), makeTorrent(mine, 0), root + QStringLiteral("/dl"), false, {}, &err);
            QVERIFY2(!own.isEmpty(), qPrintable(err));
            // its first LAN announce before the library seeds join libtorrent's announce queue (one entry per tick; each
            // seed uses up its tick sending nothing: disable_lsd): else the own torrent sits behind ~300 of them and its
            // first announce comes minutes later (a weakness of the program, noted in docs/status; not this row's)
            QVERIFY(QTest::qWaitFor([&] { listen(); return heard.value(own) > 0; }, 10000));
        }
        a.plugin->setSharedFiles(lib);
        if (round == 0) {
            QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() >= n; }, 120000));
            seeded = a.seeded;
        }
        int running = 0;
        QVERIFY(QTest::qWaitFor([&] {
            running = 0;
            for (const QString &id : std::as_const(seeded)) running += a.snap(id).state == mx::TransferState::Seeding;
            return running == n && a.snap(own).state == mx::TransferState::Seeding;
        }, 60000));
        // 15 s of announces: with the library announced that would be about 15 of shared files
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < 15000) {
            QTest::qWait(100);
            listen();
        }
        int library = 0;
        for (const QString &id : std::as_const(seeded)) library += heard.value(id);
        qInfo("round %d: announces on the LAN: own torrent %d, shared files %d (%d info hashes heard)", round, heard.value(own), library, int(heard.size()));
        // multicast comes back here (the probe above): the session's own announces must arrive, else a count of 0
        // for the shared files would say nothing
        QVERIFY2(heard.value(own) > 0, "the own torrent was not announced on the LAN");
        QCOMPARE(library, 0);
        if (round == 0) {
            // a LAN peer that downloads a shared file announces it itself: the seed connects to it. The peer has
            // no LSD of its own (the announce is the test's, above), nobody gives it the seed's address
            lt::settings_pack p;
            p.set_str(lt::settings_pack::listen_interfaces, "127.0.0.1:0");
            p.set_str(lt::settings_pack::outgoing_interfaces, "127.0.0.1");
            p.set_bool(lt::settings_pack::enable_dht, false);
            p.set_bool(lt::settings_pack::enable_lsd, false);
            p.set_bool(lt::settings_pack::enable_upnp, false);
            p.set_bool(lt::settings_pack::enable_natpmp, false);
            p.set_bool(lt::settings_pack::disable_hash_checks, true);   // it keeps no data
            lt::session_params sp(p);
            sp.disk_io_constructor = lt::disabled_disk_io_constructor;
            lt::session peer(std::move(sp));
            QVERIFY(QTest::qWaitFor([&] { return peer.listen_port() != 0; }, 10000));
            const QString want = seeded.value(QFileInfo(lib.first().path).canonicalFilePath());
            QVERIFY(!want.isEmpty());
            lt::add_torrent_params atp = lt::parse_magnet_uri(QStringLiteral("magnet:?xt=urn:btih:%1").arg(want).toStdString());
            atp.save_path = (root + QStringLiteral("/peer")).toStdString();
            // started at once: an announce made while the torrent waits for the queue (paused, auto managed: half
            // a second) brings the seed's connection to a session that refuses it ("no active torrents"), and the
            // seed tries again only about 15 s later (measured here)
            atp.flags &= ~(lt::torrent_flags::paused | lt::torrent_flags::auto_managed);
            lt::torrent_handle h = peer.add_torrent(std::move(atp));
            // as libtorrent's lsd.cpp writes it, again every 5 s as long as the file has not come (libtorrent
            // repeats its own announce too)
            const QByteArray search = QStringLiteral("BT-SEARCH * HTTP/1.1\r\nHost: 239.192.152.143:6771\r\nPort: %1\r\n"
                                                     "Infohash: %2\r\n\r\n\r\n").arg(peer.listen_port()).arg(want).toLatin1();
            int sent = 0;
            QElapsedTimer w;
            w.start();
            const bool got = QTest::qWaitFor([&] {
                if (h.status().is_seeding) return true;
                if (w.elapsed() >= sent * 5000) {
                    if (out.writeDatagram(search, lsdGroup, 6771) != search.size())
                        qWarning("the LAN peer's announce was not sent: %s", qPrintable(out.errorString()));
                    ++sent;
                }
                return false;
            }, 30000);
            const lt::torrent_status st = h.status();
            QVERIFY2(got, qPrintable(QStringLiteral("the LAN peer did not get the shared file (%1 announces from 127.0.0.1:%2, "
                                                    "%3 peers connected, %4 bytes)")
                                         .arg(sent).arg(peer.listen_port()).arg(st.num_peers).arg(st.total_wanted_done)));
            qInfo("the LAN peer got the shared file after %d announces, %lld ms", sent, qint64(w.elapsed()));
            // and from this seed (any other seed of the same torrent on this machine would have answered as well)
            QVERIFY2(QTest::qWaitFor([&] { return a.snap(want).uploadedBytes >= lib.first().size; }, 10000),
                     qPrintable(QStringLiteral("the seed sent %1 of %2 bytes").arg(a.snap(want).uploadedBytes).arg(lib.first().size)));
        } else {
            QCOMPARE(a.snap(own).state, mx::TransferState::Seeding);
        }
        a.plugin->stop();
        a.destroy();
        if (round == 0) {
            // as 6.00 and older saved them: no "disable_lsd" in the resume data of the shared files
            int rewritten = 0;
            for (const QString &id : std::as_const(seeded)) {
                QFile f(root + QStringLiteral("/a/bt/torrents/") + id + QStringLiteral(".fastresume"));
                QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(f.fileName()));
                const QByteArray b = f.readAll();
                f.close();
                lt::error_code ec;
                lt::add_torrent_params r = lt::read_resume_data(lt::span<char const>(b.constData(), b.size()), ec);
                QVERIFY2(!ec, ec.message().c_str());
                QVERIFY(r.flags & lt::torrent_flags::disable_lsd);   // as this version saves them
                r.flags &= ~lt::torrent_flags::disable_lsd;
                const std::vector<char> out = lt::write_resume_data_buf(r);
                QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
                QCOMPARE(f.write(out.data(), qint64(out.size())), qint64(out.size()));
                ++rewritten;
            }
            QCOMPARE(rewritten, n);
        }
    }
}

QTEST_GUILESS_MAIN(TstBtLibrary)

// [iss-47] round 2, audit B6: a shared file seeded as a torrent whose folder is offline (a disk that is not connected)
// keeps its torrent: nothing of it is offered (paused) and it seeds again as soon as the folder is back, without
// hashing the file again, also after a restart while the folder was missing. Unshared, it goes as before.
void TstBtLibrary::offlineLibrarySeedKept()
{
    const QString root = freshDir(QStringLiteral("offline"));
    const QString disk = root + QStringLiteral("/disk"), away = root + QStringLiteral("/disk-away");
    const QList<mx::SharedFile> lib = makeLibrary(disk, 2, QByteArrayLiteral("offline"));
    QCOMPARE(lib.size(), 2);
    const QString path = lib.first().path;
    const QString canon = QFileInfo(path).canonicalFilePath();
    const QStringList both{lib.at(0).path, lib.at(1).path};
    auto sinkOf = [](Node &n) { return dynamic_cast<mx::OfflineFilesSink *>(n.plugin.get()); };
    QString id;
    {
        Node a(root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        QVERIFY(a.start());
        a.plugin->setSharedFiles(lib);
        QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() == 2; }, 30000));
        id = a.seeded.value(canon);
        QVERIFY(!id.isEmpty());
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished && !a.snap(id).paused; }, 10000));
        mx::OfflineFilesSink *sink = sinkOf(a);
        QVERIFY2(sink, "the plugin does not hear of offline files");
        QVERIFY(QDir().rename(disk, away));
        sink->setOfflineFiles(both);
        a.plugin->setSharedFiles({});
        QVERIFY(QTest::qWaitFor([&] { return a.snap(id).paused; }, 10000));
        QTest::qWait(1000);
        QVERIFY(!a.removed.contains(id));
        QVERIFY(a.be->torrents().contains(id));
        a.plugin->stop();
    }
    Node a(root + QStringLiteral("/a"));   // started while the folder is missing
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    mx::OfflineFilesSink *sink = sinkOf(a);
    QVERIFY(sink);
    sink->setOfflineFiles(both);
    a.plugin->setSharedFiles({});   // the library's first list leaves them out
    QVERIFY(a.start());
    QVERIFY(QTest::qWaitFor([&] { return countsOf(a).libraryArrived == 2; }, 30000));
    QTest::qWait(2000);
    QVERIFY(a.be->torrents().contains(id));
    QVERIFY(a.snap(id).paused);
    qInfo("while missing after the start: \"%s\"", qPrintable(a.snap(id).statusText));
    QVERIFY(!a.snap(id).statusText.startsWith(QStringLiteral("Checking")));   // nothing to check: its pieces are known

    // the folder is back: it seeds again, nothing is hashed, a downloader gets the file
    QVERIFY(QDir().rename(away, disk));
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(lib);
    QVERIFY2(QTest::qWaitFor([&] { return !a.snap(id).paused && a.snap(id).finished; }, 30000), qPrintable(a.snap(id).statusText));
    QCOMPARE(countsOf(a).seedHashes, 0);
    QCOMPARE(a.snap(id).have.count(true), a.snap(id).have.size());
    Node b(root + QStringLiteral("/b"));
    b.create();
    QVERIFY(b.start());
    QVERIFY(metadataMs(b, a, id, root + QStringLiteral("/dl")) >= 0);
    QVERIFY2(QTest::qWaitFor([&] { return b.snap(id).finished; }, 30000), qPrintable(a.snap(id).statusText + QStringLiteral(" / ") + b.snap(id).statusText));

    // no longer shared (and not offline): it goes, as before
    a.plugin->setSharedFiles(lib.mid(1));
    QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(id); }, 10000));
}

namespace {
struct Season {
    QString root, season, aside;
    QStringList files, moved;
    explicit Season(const QString &name)
    {
        root = freshDir(name);
        season = root + QStringLiteral("/share/Sample Show/Season 1");
        aside = root + QStringLiteral("/aside");
        files = QStringList{season + QStringLiteral("/Sample Show S01E01.mkv"), season + QStringLiteral("/Sample Show S01E02.mkv")};
        moved = QStringList{aside + QStringLiteral("/1.mkv"), aside + QStringLiteral("/2.mkv")};
        makeFile(files.at(0), 300 * 1024, 7301);
        makeFile(files.at(1), 200 * 1024, 7302);
        QDir().mkpath(aside);
    }
};

bool allPaused(const Node &n, const QStringList &ids)
{
    for (const QString &id : ids)
        if (!n.snap(id).paused) return false;
    return true;
}

bool allSeeding(const Node &n, const QStringList &ids)
{
    for (const QString &id : ids)
        if (n.snap(id).paused || !n.snap(id).finished) return false;
    return true;
}

bool allKept(const Node &n, const QStringList &ids)
{
    for (const QString &id : ids)
        if (!recordsThere(n, id) || n.removed.contains(id) || !n.be->torrents().contains(id)) return false;
    return true;
}
} // namespace

// [seedkeep-617] issue 73: the files of a shared folder go while the folder stays (a drive not mounted below a mount point
// that is there, files moved out for a while). The library, wired as in the program, tells them away (offline); their
// torrents are kept, paused, with their records. Back as they were, they seed again and no file is read again: neither
// to make its torrent nor by libtorrent's check
void TstBtLibrary::awaySeedKeptAndBack()
{
#ifndef MX_HAVE_CORE
    QSKIP("needs the library (mxcore)");
#else
    CheckWatch watch;
    Season s(QStringLiteral("away-back"));
    for (const QString &f : std::as_const(s.files)) {   // written an hour ago: nothing is being written
        QFile h(f);
        QVERIFY(h.open(QIODevice::ReadWrite));
        QVERIFY(h.setFileTime(QDateTime::currentDateTime().addSecs(-3600), QFileDevice::FileModificationTime));
    }
    mx::SimpleSettings settings;
    settings.setValue(mx::keys::library::WatchFolders, false);
    settings.setValue(mx::keys::library::SharedTypes, mx::sharedTypeIds());
    settings.setValue(mx::keys::library::ShareUnlistedTypes, true);
    mx::Database db;
    QVERIFY(db.open(s.root + QStringLiteral("/library.db")));
    mx::Library lib(&settings, &db);
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    mx::NetworkPlugin *plugin = a.plugin.get();
    QObject::connect(&lib, &mx::Library::sharedFilesUpdated, plugin, [plugin](const QList<mx::SharedFile> &f) { plugin->setSharedFiles(f); });
    QObject::connect(&lib, &mx::Library::offlineFilesChanged, plugin, [sink](const QStringList &p) { sink->setOfflineFiles(p); });
    QVERIFY(a.start());
    lib.addFolder(s.root + QStringLiteral("/share"), true);
    lib.start();
    QVERIFY(lib.waitIdle(60000));
    QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() == 2; }, 30000));
    QStringList ids;
    for (const QString &f : std::as_const(s.files))
        ids << a.seeded.value(QFileInfo(f).canonicalFilePath());
    QVERIFY(!ids.contains(QString()));
    QVERIFY(QTest::qWaitFor([&] { return allSeeding(a, ids) && allKept(a, ids); }, 10000));
    QCOMPARE(countsOf(a).seedHashes, 2);

    QVERIFY(moveAll(s.files, s.moved));   // their folder stays
    lib.rescan();
    QVERIFY(lib.waitIdle(30000));
    QVERIFY(QTest::qWaitFor([&] { return allPaused(a, ids) || !allKept(a, ids); }, 10000));
    bool kept = true;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 2000) {   // never gone in between
        kept = kept && allKept(a, ids) && allPaused(a, ids);
        QTest::qWait(50);
    }
    QVERIFY2(kept, "a torrent or its record went while its file was away");
    QCOMPARE(lib.offlineFiles().size(), 2);   // told away (as offline) by the library
    lib.rescan();   // a later scan (and its list) keeps them too
    QVERIFY(lib.waitIdle(30000));
    QTest::qWait(500);
    QVERIFY(allKept(a, ids));

    QVERIFY(moveAll(s.moved, s.files));
    lib.rescan();
    QVERIFY(lib.waitIdle(30000));
    QVERIFY(QTest::qWaitFor([&] { return allSeeding(a, ids); }, 30000));
    QTest::qWait(1000);
    QCOMPARE(countsOf(a).seedHashes, 2);   // no file read again to make its torrent
    QCOMPARE(g_checkedAgain.load(), 0);    // nor by libtorrent
    for (const QString &id : std::as_const(ids))
        QCOMPARE(a.snap(id).have.count(true), a.snap(id).have.size());
    QVERIFY(allKept(a, ids));
    lib.stop();
#endif
}

// [seedkeep-617] back with another size (one episode) or with only another time (the other): neither torrent is that
// file's any more. Each is made again once, from the file as it is now, and the record of the old one goes. Here the
// library's list has them back at once (a short file read again between two of its lists)
void TstBtLibrary::awaySeedBackChanged()
{
    Season s(QStringLiteral("away-changed"));
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    QStringList ids;
    QVERIFY(seedSeason(a, s.files, &ids));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    QVERIFY(moveAll(s.files, s.moved));
    sink->setOfflineFiles(s.files);
    a.plugin->setSharedFiles({});
    QVERIFY(QTest::qWaitFor([&] { return allPaused(a, ids); }, 10000));
    {   // while away: one longer, the other the same bytes with another time
        QFile f(s.moved.at(0));
        QVERIFY(f.open(QIODevice::Append));
        f.write(QByteArray(1000, 'x'));
    }
    {
        const QDateTime later = QFileInfo(s.moved.at(1)).lastModified().addSecs(3600);
        QFile f(s.moved.at(1));
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(later, QFileDevice::FileModificationTime));
    }
    QVERIFY(moveAll(s.moved, s.files));
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listedNow(s.files));
    QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(ids.at(0)) && a.removed.contains(ids.at(1)); }, 10000));
    QVERIFY2(QTest::qWaitFor([&] { return countsOf(a).seedHashes == 4; }, 30000), qPrintable(QString::number(countsOf(a).seedHashes)));
    const QString c0 = QFileInfo(s.files.at(0)).canonicalFilePath();
    QVERIFY(QTest::qWaitFor([&] { return !a.seeded.value(c0).isEmpty() && a.seeded.value(c0) != ids.at(0); }, 30000));
    const QString again = a.seeded.value(c0);
    QVERIFY(QTest::qWaitFor([&] { return recordsGone(a, ids.at(0)); }, 10000));
    QVERIFY(QTest::qWaitFor([&] { return allSeeding(a, {again}) && recordsThere(a, again); }, 30000));
    // the other: the same bytes, so the same torrent, made again (it waits until the old one has gone)
    QVERIFY(QTest::qWaitFor([&] { return a.be->torrents().contains(ids.at(1)) && allSeeding(a, {ids.at(1)}) && recordsThere(a, ids.at(1)); }, 30000));
    QTest::qWait(1000);
    QCOMPARE(countsOf(a).seedHashes, 4);   // once each
}

// [hashkeep-618] the library's lists carry its hashes: a file back with only another time and the same SHA-1 (the library
// took a time a system gave it, or found its sampled parts the same) is the same file: its torrent stays, nothing is read.
// One back with another size is made again
void TstBtLibrary::awaySeedBackSameHashes()
{
    Season s(QStringLiteral("away-same-hashes"));
    auto listed = [](const QStringList &paths) {
        QList<mx::SharedFile> out = listedNow(paths);
        for (mx::SharedFile &f : out) {
            QFile h(f.path);
            if (h.open(QIODevice::ReadOnly)) f.hashes.sha1 = QCryptographicHash::hash(h.readAll(), QCryptographicHash::Sha1);
        }
        return out;
    };
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    a.plugin->setSharedFiles(listed(s.files));
    QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() == s.files.size(); }, 30000));
    QStringList ids;
    for (const QString &f : std::as_const(s.files)) ids << a.seeded.value(QFileInfo(f).canonicalFilePath());
    QVERIFY(!ids.contains(QString()));
    QVERIFY(QTest::qWaitFor([&] { return countsOf(a).seedHashes == 2 && recordsThere(a, ids.at(0)) && recordsThere(a, ids.at(1)); }, 30000));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    QVERIFY(moveAll(s.files, s.moved));
    sink->setOfflineFiles(s.files);
    a.plugin->setSharedFiles({});
    QVERIFY(QTest::qWaitFor([&] { return allPaused(a, ids); }, 10000));
    {
        QFile f(s.moved.at(0));
        QVERIFY(f.open(QIODevice::Append));
        f.write(QByteArray(1000, 'x'));
    }
    {
        const QDateTime later = QFileInfo(s.moved.at(1)).lastModified().addSecs(3600);
        QFile f(s.moved.at(1));
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(later, QFileDevice::FileModificationTime));
    }
    QVERIFY(moveAll(s.moved, s.files));
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listed(s.files));
    QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(ids.at(0)); }, 10000));
    QVERIFY2(QTest::qWaitFor([&] { return countsOf(a).seedHashes == 3; }, 30000), qPrintable(QString::number(countsOf(a).seedHashes)));
    QVERIFY(QTest::qWaitFor([&] { return allSeeding(a, {ids.at(1)}); }, 30000));
    QTest::qWait(1000);
    QVERIFY(!a.removed.contains(ids.at(1)));
    QCOMPARE(countsOf(a).seedHashes, 3);   // the longer one made again, the other kept
}

// [seedkeep-617] what keeps an away file's torrent ends with it: BitTorrent switched off for its folder (one season), the
// library's row of it gone (the other: its 90 days, its shared folder removed). The torrent and its record go
void TstBtLibrary::awaySeedDropped()
{
    const QString root = freshDir(QStringLiteral("away-dropped"));
    const QString one = root + QStringLiteral("/share/Sample Show/Season 1"), two = root + QStringLiteral("/share/Sample Show/Season 2");
    const QStringList files{one + QStringLiteral("/Sample Show S01E01.mkv"), two + QStringLiteral("/Sample Show S02E01.mkv")};
    const QStringList moved{root + QStringLiteral("/aside/1.mkv"), root + QStringLiteral("/aside/2.mkv")};
    makeFile(files.at(0), 200 * 1024, 7311);
    makeFile(files.at(1), 200 * 1024, 7312);
    QDir().mkpath(root + QStringLiteral("/aside"));
    NetsLibrary lib;
    Node a(root + QStringLiteral("/a"));
    a.library = &lib;
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    QStringList ids;
    QVERIFY(seedSeason(a, files, &ids));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    QVERIFY(moveAll(files, moved));
    sink->setOfflineFiles(files);
    a.plugin->setSharedFiles({});
    QVERIFY(QTest::qWaitFor([&] { return allPaused(a, ids); }, 10000));
    QTest::qWait(500);
    QVERIFY(allKept(a, ids));

    QVERIFY(lib.nets.set(two, mx::Net::BitTorrent, false));
    a.plugin->setSharedFiles({});   // the list that follows the switch
    QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(ids.at(1)) && recordsGone(a, ids.at(1)); }, 10000));
    QVERIFY(allKept(a, {ids.at(0)}));

    sink->setOfflineFiles({});   // the library forgot the other row
    a.plugin->setSharedFiles({});
    QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(ids.at(0)) && recordsGone(a, ids.at(0)); }, 10000));
}

// [seedkeep-617] started while the files are still away: the library's first list comes from its records and has them,
// before its scan finds them away. Nothing of them is offered meanwhile (another user does not even get a torrent's
// metadata), and back as they were they seed again without a reading
void TstBtLibrary::awaySeedSilentAtStart()
{
    CheckWatch watch;
    Season s(QStringLiteral("away-start"));
    QStringList ids;
    QList<mx::SharedFile> listed;
    {
        Node a(s.root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        QVERIFY(a.start());
        QVERIFY(seedSeason(a, s.files, &ids));
        listed = listedNow(s.files);
        auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
        QVERIFY(sink);
        QVERIFY(moveAll(s.files, s.moved));
        sink->setOfflineFiles(s.files);
        a.plugin->setSharedFiles({});
        QVERIFY(QTest::qWaitFor([&] { return allPaused(a, ids); }, 10000));
        QTest::qWait(500);
        a.plugin->stop();
    }
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listed);   // from the library's records: the files are not there
    QVERIFY(a.start());
    QVERIFY(QTest::qWaitFor([&] { return countsOf(a).libraryArrived == 2; }, 30000));
    Node b(s.root + QStringLiteral("/b"));
    b.create();
    QVERIFY(b.start());
    QString err;
    QCOMPARE(b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1").arg(ids.at(0)), QByteArray(), s.root + QStringLiteral("/dl"), false, {}, &err), ids.at(0));
    b.ctl->addPeer(ids.at(0), a.endpoint());
    QTest::qWait(5000);
    QVERIFY2(!b.metadata.contains(ids.at(0)), "offered while its file is away");
    QVERIFY(allPaused(a, ids));

    sink->setOfflineFiles(s.files);   // the library's scan: away
    a.plugin->setSharedFiles({});
    QTest::qWait(500);
    QVERIFY(allPaused(a, ids));

    QVERIFY(moveAll(s.moved, s.files));   // back as they were
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listedNow(s.files));
    QVERIFY2(QTest::qWaitFor([&] { return allSeeding(a, ids); }, 30000), qPrintable(a.snap(ids.at(0)).statusText));
    QCOMPARE(countsOf(a).seedHashes, 0);
    QCOMPARE(g_checkedAgain.load(), 0);
    for (const QString &id : std::as_const(ids))
        QCOMPARE(a.snap(id).have.count(true), a.snap(id).have.size());
    b.ctl->addPeer(ids.at(0), a.endpoint());
    QVERIFY2(QTest::qWaitFor([&] { return b.snap(ids.at(0)).finished; }, 60000), qPrintable(b.snap(ids.at(0)).statusText));
}

// [seedkeep-617] the same file at two shared places (a copy: one torrent for both), one of them away: the one listed is
// seeded, at its place (its torrent is not kept paused for the away copy)
void TstBtLibrary::awaySeedCopyListed()
{
    const QString root = freshDir(QStringLiteral("copy-listed"));
    const QString first = root + QStringLiteral("/share/Incoming/Sample Show S01E04.mkv");
    const QString copy = root + QStringLiteral("/share/Sample Show/Season 1/Sample Show S01E04.mkv");
    const QString aside = root + QStringLiteral("/aside/4.mkv");
    makeFile(first, 250 * 1024, 7331);
    makeFile(copy, 250 * 1024, 7331);
    QDir().mkpath(QFileInfo(aside).absolutePath());
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    QStringList ids;
    QVERIFY(seedSeason(a, {first, copy}, &ids));
    QCOMPARE(ids.at(0), ids.at(1));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    QVERIFY(QFile::rename(first, aside));   // the first place is away
    sink->setOfflineFiles({first});
    a.plugin->setSharedFiles(listedNow({copy}));
    const QString c = QFileInfo(copy).canonicalFilePath();
    QVERIFY2(QTest::qWaitFor([&] {
        const QString id = a.seeded.value(c);
        return !id.isEmpty() && a.snap(id).finished && !a.snap(id).paused && a.snap(id).savePath == QFileInfo(copy).absolutePath();
    }, 30000), qPrintable(QStringLiteral("paused %1 in %2").arg(a.snap(ids.at(0)).paused).arg(a.snap(ids.at(0)).savePath)));
}

// [rev-seedkeep-617] the commonest form of issue 73: the drive is there at the quit and not mounted at the next start.
// The library's first list (its records) still has the files; its scan then finds them away. Nothing of them may be
// offered meanwhile, and back as they were they must seed again without a reading (neither made again nor checked)
void TstBtLibrary::revAwayAtNextStart()
{
    CheckWatch watch;
    Season s(QStringLiteral("rev-away-next-start"));
    QStringList ids;
    QList<mx::SharedFile> listed;
    {
        Node a(s.root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        QVERIFY(a.start());
        QVERIFY(seedSeason(a, s.files, &ids));
        listed = listedNow(s.files);
        QTest::qWait(500);
        a.plugin->stop();   // seeding at the quit
    }
    QVERIFY(moveAll(s.files, s.moved));   // the drive is not mounted at the next start
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listed);   // from the library's records: the files are not there
    QVERIFY(a.start());
    QVERIFY(QTest::qWaitFor([&] { return countsOf(a).libraryArrived == 2; }, 30000));
    Node b(s.root + QStringLiteral("/b"));
    b.create();
    QVERIFY(b.start());
    QString err;
    QCOMPARE(b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1").arg(ids.at(0)), QByteArray(), s.root + QStringLiteral("/dl"), false, {}, &err), ids.at(0));
    b.ctl->addPeer(ids.at(0), a.endpoint());
    QTest::qWait(4000);   // the seconds before the library's scan has found them away
    const bool offered = b.metadata.contains(ids.at(0));
    sink->setOfflineFiles(s.files);   // the library's scan: away
    a.plugin->setSharedFiles({});
    QVERIFY(QTest::qWaitFor([&] { return allPaused(a, ids); }, 10000));
    QTest::qWait(500);
    QVERIFY(allKept(a, ids));
    QVERIFY(moveAll(s.moved, s.files));   // back as they were
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listedNow(s.files));
    QVERIFY2(QTest::qWaitFor([&] { return allSeeding(a, ids); }, 30000), qPrintable(a.snap(ids.at(0)).statusText));
    QTest::qWait(1000);
    qInfo("offered while away: %d, checked again: %d, made again: %d", int(offered), g_checkedAgain.load(), countsOf(a).seedHashes);
    QCOMPARE(countsOf(a).seedHashes, 0);
    QCOMPARE(g_checkedAgain.load(), 0);   // libtorrent's check reads the whole file
    QVERIFY2(!offered, "its torrent was offered while its file was away");
}

// [rev-seedkeep-617] a shared folder named through a link (~/Videos -> a drive): the library spells the files through the
// link, the plugin keeps them by their real path. One file goes, later another: the first must stay kept when the
// offline list is told again (its real path cannot be asked of the disk any more)
void TstBtLibrary::revAwayThroughLink()
{
#ifdef Q_OS_WIN
    // QFile::link makes a shortcut file there, which the system does not follow as a folder
    QSKIP("needs a link to a folder that the system follows");
#endif
    Season s(QStringLiteral("rev-away-link"));
    const QString link = s.root + QStringLiteral("/Videos");
    QVERIFY(QFile::link(s.root + QStringLiteral("/share"), link));
    const QStringList named{link + QStringLiteral("/Sample Show/Season 1/Sample Show S01E01.mkv"),
                            link + QStringLiteral("/Sample Show/Season 1/Sample Show S01E02.mkv")};
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    QStringList ids;
    QVERIFY(seedSeason(a, named, &ids));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    QVERIFY(QFile::rename(s.files.at(0), s.moved.at(0)));   // the first episode goes
    sink->setOfflineFiles({named.at(0)});
    a.plugin->setSharedFiles(listedNow({named.at(1)}));
    QVERIFY(QTest::qWaitFor([&] { return allPaused(a, {ids.at(0)}); }, 10000));
    QTest::qWait(500);
    QVERIFY(allKept(a, ids));
    QVERIFY(QFile::rename(s.files.at(1), s.moved.at(1)));   // later the second
    sink->setOfflineFiles(named);
    a.plugin->setSharedFiles({});
    QVERIFY(QTest::qWaitFor([&] { return allPaused(a, ids) || !allKept(a, ids); }, 10000));
    QTest::qWait(1000);
    QVERIFY2(allKept(a, ids), "the first episode's torrent went when the offline list was told again");
}

// [rev-seedkeep-617] a session whose first list already leaves the file out (kept, held from the start): nothing of it
// was listed in this session. It comes back with the same size and other bytes and time (a tag edited in place): its
// torrent is not that file's, it must be made again
void TstBtLibrary::revBackChangedNothingListed()
{
    Season s(QStringLiteral("rev-changed-unlisted"));
    QStringList ids;
    {
        Node a(s.root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        QVERIFY(a.start());
        QVERIFY(seedSeason(a, s.files, &ids));
        auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
        QVERIFY(sink);
        QVERIFY(moveAll(s.files, s.moved));
        sink->setOfflineFiles(s.files);
        a.plugin->setSharedFiles({});
        QVERIFY(QTest::qWaitFor([&] { return allPaused(a, ids); }, 10000));
        QTest::qWait(500);
        a.plugin->stop();
    }
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    sink->setOfflineFiles(s.files);
    a.plugin->setSharedFiles({});   // the first list this session leaves them out
    QVERIFY(a.start());
    QVERIFY(QTest::qWaitFor([&] { return countsOf(a).libraryArrived == 2; }, 30000));
    QTest::qWait(1000);
    QVERIFY(allKept(a, ids));
    {   // while away: the same size, other bytes at the start, a later time
        QFile f(s.moved.at(0));
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.seek(0));
        f.write(QByteArray(4096, 'T'));
        f.close();
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(QDateTime::currentDateTime().addSecs(60), QFileDevice::FileModificationTime));
    }
    QVERIFY(moveAll(s.moved, s.files));
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listedNow(s.files));
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.contains(ids.at(0)); }, 10000), "the old torrent seeds the changed file");
    QVERIFY(!a.removed.contains(ids.at(1)));
}

// [rev-seedkeep-617] the user moves a shared file to another folder of the shares outside OctoMX, under the same name (from
// Incoming to its season's folder): the old place is away for the library (90 days), the file is listed at the new one.
// Its torrent is the same (a single file torrent of the same name and bytes): the file at its new place must be seeded
void TstBtLibrary::revMovedWithinShares()
{
    const QString root = freshDir(QStringLiteral("rev-moved"));
    const QString from = root + QStringLiteral("/share/Incoming/Sample Show S01E03.mkv");
    const QString to = root + QStringLiteral("/share/Sample Show/Season 1/Sample Show S01E03.mkv");
    makeFile(from, 250 * 1024, 7321);
    QDir().mkpath(QFileInfo(to).absolutePath());
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    QStringList ids;
    QVERIFY(seedSeason(a, {from}, &ids));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    QVERIFY(QFile::rename(from, to));
    sink->setOfflineFiles({from});   // the old place: missing below a shared folder that is there
    a.plugin->setSharedFiles(listedNow({to}));
    const QString c = QFileInfo(to).canonicalFilePath();
    QVERIFY(QTest::qWaitFor([&] { return !a.seeded.value(c).isEmpty(); }, 30000));
    const QString id = a.seeded.value(c);
    QVERIFY2(QTest::qWaitFor([&] { return a.snap(id).finished && !a.snap(id).paused && a.snap(id).savePath == QFileInfo(to).absolutePath(); }, 30000),
             qPrintable(QStringLiteral("%1 paused %2 in %3").arg(id).arg(a.snap(id).paused).arg(a.snap(id).savePath)));
    a.plugin->setSharedFiles(listedNow({to}));   // a later list keeps it so
    QTest::qWait(1000);
    QVERIFY(!a.snap(id).paused);
}

// [rev2-seedkeep-617] the same episode under the same name in two shared folders, one on a drive that comes and goes (an
// external disk: its folder offline, or a disk under a mount point: away). Each time the drive goes and comes, nothing
// should be read again: the copy that stays is there all along, the other comes back as it was
void TstBtLibrary::rev2CopyAcrossCycles()
{
    const QString root = freshDir(QStringLiteral("rev2-copy-cycles"));
    const QString onDisk = root + QStringLiteral("/disk/Sample Show/Sample Show S01E05.mkv");
    const QString copy = root + QStringLiteral("/share/Sample Show/Sample Show S01E05.mkv");
    const QString aside = root + QStringLiteral("/aside/5.mkv");
    makeFile(onDisk, 250 * 1024, 7341);
    makeFile(copy, 250 * 1024, 7341);
    QDir().mkpath(QFileInfo(aside).absolutePath());
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    QStringList ids;
    QVERIFY(seedSeason(a, {onDisk, copy}, &ids));
    QCOMPARE(ids.at(0), ids.at(1));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    QTest::qWait(500);
    const int hashedAtFirst = countsOf(a).seedHashes;
    for (int cycle = 0; cycle < 2; ++cycle) {
        QVERIFY(QFile::rename(onDisk, aside));   // the drive goes
        sink->setOfflineFiles({onDisk});
        a.plugin->setSharedFiles(listedNow({copy}));
        QTest::qWait(3000);
        QVERIFY(QFile::rename(aside, onDisk));   // and comes back as it was
        sink->setOfflineFiles({});
        a.plugin->setSharedFiles(listedNow({onDisk, copy}));
        QTest::qWait(3000);
    }
    qInfo("files read to make torrents: %d at first, %d after two cycles", hashedAtFirst, countsOf(a).seedHashes);
    QCOMPARE(countsOf(a).seedHashes, hashedAtFirst);
}

namespace {
// [seedcopy-618] the same episode in two shared folders: one on a drive that comes and goes, the other on the disk of the
// computer; `aside` is where the drive's file is while the drive is not there
struct Copies {
    QString root, onDrive, copy, aside;
    Copies(const QString &name, quint32 seed, qint64 size = 250 * 1024)
    {
        root = freshDir(name);
        onDrive = root + QStringLiteral("/drive/Sample Show/Sample Show S01E06.mkv");
        copy = root + QStringLiteral("/share/Sample Show/Sample Show S01E06.mkv");
        aside = root + QStringLiteral("/aside/6.mkv");
        makeFile(onDrive, size, seed);
        makeFile(copy, size, seed);
        QDir().mkpath(QFileInfo(aside).absolutePath());
    }
};

// `first` seeded alone (its torrent is made there), then both listed: the other is read once, and is a copy of that
// torrent. The torrent's id, empty when it did not go so
QString seedWithCopy(Node &a, const QString &first, const QString &second)
{
    QStringList ids;
    if (!seedSeason(a, {first}, &ids))
        return QString();
    a.plugin->setSharedFiles(listedNow({first, second}));
    const QString c = QFileInfo(second).canonicalFilePath();
    if (!QTest::qWaitFor([&] { return a.seeded.value(c) == ids.at(0); }, 30000) || countsOf(a).seedHashes != 2)
        return QString();
    return ids.at(0);
}

// the torrent seeds from that file (its record is of that place), whole
bool seedsFrom(const Node &n, const QString &id, const QString &path)
{
    const mx::TorrentSnapshot s = n.snap(id);
    return s.finished && !s.paused && s.savePath == QFileInfo(path).absolutePath() && s.seededPath == QFileInfo(path).canonicalFilePath()
           && s.have.count(true) == s.have.size() && recordsThere(n, id);
}

QString whereIs(const Node &n, const QString &id)
{
    const mx::TorrentSnapshot s = n.snap(id);
    return QStringLiteral("paused %1 finished %2 at %3").arg(int(s.paused)).arg(int(s.finished)).arg(s.seededPath);
}

// the drive goes (its file away below its shared folder, or the folder offline: told alike) and comes back
void driveGoes(Node &a, const Copies &s, const QStringList &listed)
{
    QVERIFY(QFile::rename(s.onDrive, s.aside));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    sink->setOfflineFiles({s.onDrive});
    a.plugin->setSharedFiles(listedNow(listed));
}
void driveComes(Node &a, const Copies &s, const QStringList &listed)
{
    QVERIFY(QFile::rename(s.aside, s.onDrive));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listedNow(listed));
}
} // namespace

// [seedcopy-618] the torrent is made at the copy that stays. Another user downloads it while the drive goes and comes,
// twice: the upload goes on to its end, the torrent is never paused nor removed, nothing is read again
void TstBtLibrary::copyStaysUploadsGoOn()
{
#ifndef MX_HAVE_CORE
    QSKIP("needs the rate limiter (mxcore)");
#else
    CheckWatch watch;
    Copies s(QStringLiteral("copy-uploads"), 7351, 3 * 1024 * 1024);
    mx::CoreRateLimiter limiter(nullptr);   // the seed sends slowly: the download runs while the drive goes and comes
    QTimer tick;
    tick.setInterval(1000);
    connect(&tick, &QTimer::timeout, &limiter, &mx::CoreRateLimiter::tick);
    tick.start();
    limiter.setLimits(0, 150 * 1024);
    Node a(s.root + QStringLiteral("/a"), /*limitLan*/ true);
    a.limiter = &limiter;
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedWithCopy(a, s.copy, s.onDrive);
    QVERIFY(!id.isEmpty());
    QVERIFY(seedsFrom(a, id, s.copy));
    Node b(s.root + QStringLiteral("/b"));
    b.create();
    QVERIFY(b.start());
    QString err;
    QCOMPARE(b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1").arg(id), QByteArray(), s.root + QStringLiteral("/dl"), false, {}, &err), id);
    b.ctl->addPeer(id, a.endpoint());
    QVERIFY2(QTest::qWaitFor([&] { return b.snap(id).totalDone > 200 * 1024 && !a.uploads.isEmpty(); }, 60000), qPrintable(b.snap(id).statusText));
    bool paused = false;
    for (int cycle = 0; cycle < 2; ++cycle) {
        driveGoes(a, s, {s.copy});
        for (int i = 0; i < 15; ++i, QTest::qWait(100))
            paused = paused || a.snap(id).paused;
        driveComes(a, s, {s.onDrive, s.copy});
        for (int i = 0; i < 15; ++i, QTest::qWait(100))
            paused = paused || a.snap(id).paused;
    }
    QVERIFY2(!b.snap(id).finished, "the download ended before the drive went and came: the row proves nothing");
    QVERIFY(!paused);
    QVERIFY(!a.removed.contains(id));
    QVERIFY2(QTest::qWaitFor([&] { return b.snap(id).finished; }, 120000), qPrintable(b.snap(id).statusText));
    for (const mx::TransferInfo &t : std::as_const(a.uploads))
        QVERIFY2(!QString(t.statusText).startsWith(QLatin1String("Stopped")), qPrintable(QString(t.statusText)));
    QCOMPARE(countsOf(a).seedHashes, 2);
    QCOMPARE(g_checkedAgain.load(), 0);
    QVERIFY(seedsFrom(a, id, s.copy));
    QVERIFY(!a.removed.contains(id));
#endif
}

// [seedcopy-618] the torrent is made on the drive. The drive goes: the torrent goes on from the copy, without a reading
// (removed and added again there: its record is of the copy's place now). The drive comes back as it was: nothing
// happens; it goes again: nothing happens (the torrent is the copy's)
void TstBtLibrary::copyAwayTorrentGoesToCopy()
{
    CheckWatch watch;
    Copies s(QStringLiteral("copy-goes-to-copy"), 7352);
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedWithCopy(a, s.onDrive, s.copy);
    QVERIFY(!id.isEmpty());
    QVERIFY(seedsFrom(a, id, s.onDrive));
    driveGoes(a, s, {s.copy});
    QVERIFY2(QTest::qWaitFor([&] { return seedsFrom(a, id, s.copy); }, 30000), qPrintable(whereIs(a, id)));
    QTest::qWait(1000);
    QCOMPARE(countsOf(a).seedHashes, 2);
    QCOMPARE(g_checkedAgain.load(), 0);
    const int removals = int(a.removed.count(id));
    driveComes(a, s, {s.onDrive, s.copy});
    QTest::qWait(1500);
    QVERIFY(seedsFrom(a, id, s.copy));
    driveGoes(a, s, {s.copy});
    QTest::qWait(1500);
    QVERIFY2(seedsFrom(a, id, s.copy), qPrintable(whereIs(a, id)));
    driveComes(a, s, {s.onDrive, s.copy});
    QTest::qWait(1500);
    QVERIFY(seedsFrom(a, id, s.copy));
    QCOMPARE(int(a.removed.count(id)), removals);
    QCOMPARE(countsOf(a).seedHashes, 2);
    QCOMPARE(g_checkedAgain.load(), 0);
}

// [seedcopy-618] the drive is not there at the next start, the torrent's record is of its place. The library's first list
// (its records) has both: the copy is read, as at every start (no record names it). The library's scan finds the drive's
// file away: the torrent goes on from the copy, without a second reading; back as it was, nothing more
void TstBtLibrary::copyAwayAtNextStart()
{
    CheckWatch watch;
    Copies s(QStringLiteral("copy-next-start"), 7353);
    QString id;
    const QList<mx::SharedFile> listed = listedNow({s.onDrive, s.copy});
    {
        Node a(s.root + QStringLiteral("/a"));
        a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        a.create();
        QVERIFY(a.start());
        id = seedWithCopy(a, s.onDrive, s.copy);
        QVERIFY(!id.isEmpty());
        QTest::qWait(500);
        a.plugin->stop();
    }
    QVERIFY(QFile::rename(s.onDrive, s.aside));   // the drive is not mounted at the next start
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listed);   // from the library's records
    QVERIFY(a.start());
    QVERIFY(QTest::qWaitFor([&] { return countsOf(a).libraryArrived == 1; }, 30000));
    const QString c = QFileInfo(s.copy).canonicalFilePath();
    QVERIFY(QTest::qWaitFor([&] { return a.seeded.value(c) == id; }, 30000));
    QCOMPARE(countsOf(a).seedHashes, 1);
    sink->setOfflineFiles({s.onDrive});   // the library's scan: away
    a.plugin->setSharedFiles(listedNow({s.copy}));
    QVERIFY2(QTest::qWaitFor([&] { return seedsFrom(a, id, s.copy); }, 30000), qPrintable(whereIs(a, id)));
    QTest::qWait(1000);
    QCOMPARE(countsOf(a).seedHashes, 1);
    driveComes(a, s, {s.onDrive, s.copy});
    QTest::qWait(1500);
    QVERIFY(seedsFrom(a, id, s.copy));
    QCOMPARE(countsOf(a).seedHashes, 1);
    QCOMPARE(g_checkedAgain.load(), 0);
}

// [seedcopy-618] the drive's file comes back changed (a tag written while it was away): it is read again, as a file of its
// own (another torrent); the torrent of the copy stays as it is
void TstBtLibrary::copyAwayBackChanged()
{
    Copies s(QStringLiteral("copy-back-changed"), 7354);
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedWithCopy(a, s.onDrive, s.copy);
    QVERIFY(!id.isEmpty());
    driveGoes(a, s, {s.copy});
    QVERIFY2(QTest::qWaitFor([&] { return seedsFrom(a, id, s.copy); }, 30000), qPrintable(whereIs(a, id)));
    const int removals = int(a.removed.count(id));
    {
        QFile f(s.aside);
        QVERIFY(f.open(QIODevice::Append));
        f.write(QByteArray(1000, 'x'));
    }
    driveComes(a, s, {s.onDrive, s.copy});
    const QString c = QFileInfo(s.onDrive).canonicalFilePath();
    QVERIFY(QTest::qWaitFor([&] { return !a.seeded.value(c).isEmpty() && a.seeded.value(c) != id; }, 30000));
    const QString other = a.seeded.value(c);
    QVERIFY(QTest::qWaitFor([&] { return seedsFrom(a, other, s.onDrive); }, 30000));
    QTest::qWait(500);
    QCOMPARE(countsOf(a).seedHashes, 3);
    QVERIFY(seedsFrom(a, id, s.copy));
    QCOMPARE(int(a.removed.count(id)), removals);
}

// [seedcopy-618] the copy was touched after it was read (here only its time): when the drive goes it is not known to be
// the torrent's file. As before 6.18, the torrent goes and the copy is read again, once; then it seeds from there
void TstBtLibrary::copyChangedSinceReadIsReadAgain()
{
    Copies s(QStringLiteral("copy-changed-since"), 7355);
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedWithCopy(a, s.onDrive, s.copy);
    QVERIFY(!id.isEmpty());
    {
        const QDateTime later = QFileInfo(s.copy).lastModified().addSecs(3600);
        QFile f(s.copy);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(later, QFileDevice::FileModificationTime));
    }
    a.plugin->setSharedFiles(listedNow({s.onDrive, s.copy}));
    QTest::qWait(500);
    driveGoes(a, s, {s.copy});
    QVERIFY2(QTest::qWaitFor([&] { return countsOf(a).seedHashes == 3; }, 30000), qPrintable(QString::number(countsOf(a).seedHashes)));
    QVERIFY2(QTest::qWaitFor([&] { return seedsFrom(a, id, s.copy); }, 30000), qPrintable(whereIs(a, id)));
    driveComes(a, s, {s.onDrive, s.copy});
    QTest::qWait(1500);
    QCOMPARE(countsOf(a).seedHashes, 4);   // the drive's file: nothing of it was kept when the torrent went
    QVERIFY(seedsFrom(a, id, s.copy));
}

// [seedcopy-618] the drive is away and the user unshares the copy that carries the torrent: the torrent goes with its
// record, as for any file no longer shared (no place of it is listed). The drive's file, back, is read once
void TstBtLibrary::copyStayingUnsharedWhileAway()
{
    Copies s(QStringLiteral("copy-unshared-away"), 7356);
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedWithCopy(a, s.copy, s.onDrive);
    QVERIFY(!id.isEmpty());
    driveGoes(a, s, {s.copy});
    QTest::qWait(1000);
    QVERIFY(seedsFrom(a, id, s.copy));
    QVERIFY(!a.removed.contains(id));
    a.plugin->setSharedFiles({});   // the copy unshared; the drive's file is still away
    QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(id) && recordsGone(a, id); }, 10000));
    QVERIFY(QFileInfo::exists(s.copy) && QFileInfo::exists(s.aside));   // no file of the user's is touched
    driveComes(a, s, {s.onDrive});
    QVERIFY2(QTest::qWaitFor([&] { return countsOf(a).seedHashes == 3 && seedsFrom(a, id, s.onDrive); }, 30000), qPrintable(whereIs(a, id)));
}

// [seedcopy-618] the drive is away and the copy that carries the torrent goes too (deleted or moved out: the library
// tells it away): the torrent is kept, paused (6.17). The drive's file comes back as it was: the torrent goes on from it
// without a reading (it was read in this session as a copy)
void TstBtLibrary::copyStayingGoesWhileAway()
{
    CheckWatch watch;
    Copies s(QStringLiteral("copy-both-away"), 7357);
    const QString copyAside = s.root + QStringLiteral("/aside/copy.mkv");
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedWithCopy(a, s.copy, s.onDrive);
    QVERIFY(!id.isEmpty());
    driveGoes(a, s, {s.copy});
    QTest::qWait(1000);
    QVERIFY(seedsFrom(a, id, s.copy));
    auto *sink = dynamic_cast<mx::OfflineFilesSink *>(a.plugin.get());
    QVERIFY(sink);
    QVERIFY(QFile::rename(s.copy, copyAside));
    sink->setOfflineFiles({s.onDrive, s.copy});
    a.plugin->setSharedFiles({});
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).paused; }, 10000));
    QTest::qWait(500);
    QVERIFY(allKept(a, {id}));
    QVERIFY(QFile::rename(s.aside, s.onDrive));   // the drive comes back, as it was
    sink->setOfflineFiles({s.copy});
    a.plugin->setSharedFiles(listedNow({s.onDrive}));
    QVERIFY2(QTest::qWaitFor([&] { return seedsFrom(a, id, s.onDrive); }, 30000), qPrintable(whereIs(a, id)));
    QTest::qWait(1000);
    QCOMPARE(countsOf(a).seedHashes, 2);
    QVERIFY(QFile::rename(copyAside, s.copy));   // and the copy too
    sink->setOfflineFiles({});
    a.plugin->setSharedFiles(listedNow({s.onDrive, s.copy}));
    QTest::qWait(1500);
    QVERIFY(seedsFrom(a, id, s.onDrive));
    QCOMPARE(countsOf(a).seedHashes, 2);
    QCOMPARE(g_checkedAgain.load(), 0);
}

// [seedcopy-618] the user unshares the place the torrent was made at while the copy stays listed: the torrent goes on from
// the copy without a reading. Shared again, that place is read once (nothing of it is kept once it is unshared)
void TstBtLibrary::copyUnsharedPlaceGoes()
{
    Copies s(QStringLiteral("copy-unshared-place"), 7358);
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedWithCopy(a, s.onDrive, s.copy);
    QVERIFY(!id.isEmpty());
    a.plugin->setSharedFiles(listedNow({s.copy}));   // unshared, not away
    QVERIFY2(QTest::qWaitFor([&] { return seedsFrom(a, id, s.copy); }, 30000), qPrintable(whereIs(a, id)));
    QTest::qWait(500);
    QCOMPARE(countsOf(a).seedHashes, 2);
    a.plugin->setSharedFiles(listedNow({s.onDrive, s.copy}));   // shared again
    const QString c = QFileInfo(s.onDrive).canonicalFilePath();
    QVERIFY(QTest::qWaitFor([&] { return countsOf(a).seedHashes == 3 && a.seeded.value(c) == id; }, 30000));
    QTest::qWait(500);
    QVERIFY(seedsFrom(a, id, s.copy));
}

// [rev-seedcopy-618] the copy was changed after its reading but keeps its size and time (written in place, its time set
// back: the limit of the library's own rule). The drive goes: the torrent moves to the copy without a reading, in seed
// mode. libtorrent checks each piece before it sends it: another user never completes the torrent from the wrong bytes,
// and the torrent is made again from the copy as it is now
void TstBtLibrary::revCopyChangedSameTimeNotServed()
{
    Copies s(QStringLiteral("rev-copy-same-time"), 7351);
    Node a(s.root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedWithCopy(a, s.onDrive, s.copy);
    QVERIFY(!id.isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return seedsFrom(a, id, s.onDrive); }, 10000));
    {   // the copy: other bytes in its first piece, the same size, its time set back
        const QDateTime was = QFileInfo(s.copy).lastModified();
        QFile f(s.copy);
        QVERIFY(f.open(QIODevice::ReadWrite));
        f.write(QByteArray(4096, 'Z'));
        f.close();
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.setFileTime(was, QFileDevice::FileModificationTime));
        f.close();
        QCOMPARE(QFileInfo(s.copy).lastModified(), was);
    }
    driveGoes(a, s, {s.copy});
    QVERIFY2(QTest::qWaitFor([&] { return a.snap(id).seededPath == QFileInfo(s.copy).canonicalFilePath() || a.removed.contains(id); }, 15000), qPrintable(whereIs(a, id)));
    const int hashedAfterMove = countsOf(a).seedHashes;
    Node b(s.root + QStringLiteral("/b"));
    b.create();
    QVERIFY(b.start());
    QString err;
    QCOMPARE(b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1").arg(id), QByteArray(), s.root + QStringLiteral("/dl"), false, {}, &err), id);
    b.ctl->addPeer(id, a.endpoint());
    QElapsedTimer t;
    t.start();
    bool done = false;
    while (t.elapsed() < 20000 && !done) {
        done = b.snap(id).finished;
        QTest::qWait(200);
    }
    const QString c = QFileInfo(s.copy).canonicalFilePath();
    qInfo("moved without reading: %d; peer finished: %d; a now: %s; made again: %s (reads %d -> %d)", int(hashedAfterMove == 2), int(done),
          qPrintable(whereIs(a, id)), qPrintable(a.seeded.value(c)), hashedAfterMove, countsOf(a).seedHashes);
    QVERIFY2(!done, "another user completed the torrent from bytes that are not its file");
    // libtorrent found a piece that does not match: checked, not whole, the torrent goes ([lt-1] "the file changed"); the
    // copy is seeded as it is now from the library's next list (its time did not change: no list of its own comes)
    QVERIFY2(QTest::qWaitFor([&] { return a.removed.contains(id); }, 30000), qPrintable(whereIs(a, id)));
    a.plugin->setSharedFiles(listedNow({s.copy}));
    QVERIFY2(QTest::qWaitFor([&] { return !a.seeded.value(c).isEmpty() && a.seeded.value(c) != id; }, 30000),
             "the copy as it is now is not seeded with a torrent of its own");
}

// [pub-618] issue 78: making the torrent of a big shared file reads all of it, on a machine with little memory too. What
// it read does not stay in the system's disk cache (mx::background::Reader drops the pages behind the read), and adding
// the torrent (seed mode) reads nothing more. Linux only: mincore() tells what is in the cache
void TstBtLibrary::librarySeedLeavesNoDiskCache()
{
#if !defined(Q_OS_LINUX)
    QSKIP("only Linux tells which pages of a file are in the disk cache");
#else
    // a gigabyte read at the idle priority of the library's hashing: a ctest entry of its own (bt_library_cache), and
    // only on purpose (review 6: it writes a gigabyte), as the long uplimit rows
    if (!qEnvironmentVariableIsSet("MX_BT_CACHE_ROW"))
        QSKIP("run as bt_library_cache");
    if (!qEnvironmentVariableIsSet("MX_REV_LIMIT"))
        QSKIP("writes a gigabyte: MX_REV_LIMIT=1");
    struct Lib : mx::LibraryAccess {
        std::shared_ptr<mx::HashGate> gate = std::make_shared<mx::HashGate>();
        QList<mx::SharedFile> sharedFiles() const override { return {}; }
        bool findByHash(const mx::FileHashes &, mx::SharedFile *) const override { return false; }
        QByteArray read(const mx::FileHashes &, qint64, qint64) override { return {}; }
        QList<QByteArray> ed2kPartHashes(const mx::FileHashes &) const override { return {}; }
        std::shared_ptr<mx::HashGate> hashGate() const override { return gate; }
    } lib;
    constexpr qint64 MB = 1024 * 1024;
    const qint64 size = qEnvironmentVariableIntValue("MX_BT_CACHE_MB") > 0 ? qEnvironmentVariableIntValue("MX_BT_CACHE_MB") * MB : 1024 * MB;
    const QString root = freshDir(QStringLiteral("cache"));
    // review 6: the big file under a folder of a FIXED name (not the run's own, which carries its process id), emptied
    // first: what a run stopped by the watchdog left is removed by the next one
    const QString bigDir = (qEnvironmentVariableIsSet("MX_BT_TEST_DIR") ? qEnvironmentVariable("MX_BT_TEST_DIR") : QCoreApplication::applicationDirPath())
                           + QStringLiteral("/bt-cache-row");
    QDir(bigDir).removeRecursively();
    const auto gone = qScopeGuard([bigDir] { QDir(bigDir).removeRecursively(); });
    const QString path = bigDir + QStringLiteral("/lib/movie.bin");
    makeFile(path, size, 78);
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(fdatasync(f.handle()), 0);
        posix_fadvise(f.handle(), 0, 0, POSIX_FADV_DONTNEED);
    }
    const double before = mx::background::cachedShare(path);
    if (before < 0 || before > 0.01) {
        QFile::remove(path);
        QSKIP("this file system keeps the pages (tmpfs) or does not tell");
    }
    qInfo("%s: the file is written and out of the cache, its torrent is made now", qPrintable(QTime::currentTime().toString()));
    Node a(root + QStringLiteral("/a"));
    a.library = &lib;
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    a.plugin->setSharedFiles(listedNow({path}));
    QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() == 1; }, 240000));
    qInfo("%s: made", qPrintable(QTime::currentTime().toString()));
    const QString id = a.seeded.begin().value();
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, 20000));
    QTest::qWait(2000);   // libtorrent has it in seed mode: nothing more is read
    const double after = mx::background::cachedShare(path);
    qInfo("a library seed of %lld MiB: %.1f MiB of it in the disk cache after its torrent was made", static_cast<long long>(size / MB),
          after * double(size) / double(MB));
    a.plugin->stop();
    a.destroy();
    QFile::remove(path);
    QVERIFY2(after >= 0 && after * double(size) <= double(8 * MB), qPrintable(QString::number(after * double(size) / double(MB))));
#endif
}

#include "tst_bt_library.moc"
