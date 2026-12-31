// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: BitTorrent plugin: seed/download, pause/resume/remove, wanted files, URL add.
#include <QtCore/QDateTime>
#include <QtCore/QElapsedTimer>
#include <QtCore/QScopeGuard>
#include <QtCore/QUrl>
#include <QtCore/QUrlQuery>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

#include <libtorrent/read_resume_data.hpp>

#include "bt_test_util.h"
#include "mx/net_policy.h"

using namespace bttest;

class TstBtTransfer : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { mx::registerMetaTypes(); }
    void seedLocalFileAndDownload();
    void multiFileWantedPauseResumeRemove();
    void addFromHttpUrl();
    void aTorrentLinkIsNotSentHomeByTheInternet();
    void liveReconfigureAndServers();
    void aSeedOfEightToFifteenPiecesIsKeptInTheResumeData();   // [lt4-618]
    void aGoodPeerInOneFailedPieceIsNotBanned();               // [lt4-618]
};

namespace {
// [lt4-618] the resume data a node wrote for a torrent (empty params when it cannot be read)
lt::add_torrent_params resumeOf(const Node &n, const QString &id, bool *ok)
{
    QFile f(n.profile + QStringLiteral("/bt/torrents/%1.fastresume").arg(id));
    *ok = f.open(QIODevice::ReadOnly);
    if (!*ok) return {};
    const QByteArray b = f.readAll();
    lt::error_code ec;
    lt::add_torrent_params p = lt::read_resume_data(lt::span<char const>(b.constData(), b.size()), ec);
    *ok = !ec;
    return p;
}

QDateTime resumeTime(const Node &n, const QString &id)
{
    return QFileInfo(n.profile + QStringLiteral("/bt/torrents/%1.fastresume").arg(id)).lastModified();
}

// [lt4-618] the index of the file of a torrent whose path ends with this name (-1: none)
int fileIndex(const QByteArray &tor, const QString &name)
{
    lt::error_code ec;
    const lt::add_torrent_params parsed = lt::load_torrent_buffer(lt::span<char const>(tor.constData(), tor.size()), ec, lt::load_torrent_limits{});
    if (!parsed.ti) return -1;
    for (int i = 0; i < parsed.ti->num_files(); ++i)
        if (QString::fromStdString(parsed.ti->layout().file_path(lt::file_index_t(i))).endsWith(name)) return i;
    return -1;
}
} // namespace

void TstBtTransfer::seedLocalFileAndDownload()
{
    const QString root = freshDir(QStringLiteral("transfer1"));
    const QString src = root + QStringLiteral("/share/octomx-test-32M.bin");
    makeFile(src, 32 * 1024 * 1024 + 12345, 1);

    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"), /*limitLan*/ true);
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    QCOMPARE(a.plugin->net(), mx::Net::BitTorrent);
    QVERIFY(a.plugin->capabilities() & mx::NetworkPlugin::CanServe);

    QString err;
    QVERIFY(!a.be->seedLocalFile(root + QStringLiteral("/nope.bin"), &err));
    QVERIFY(!err.isEmpty());
    int progressEvents = 0;
    connect(a.ev, &mx::BitTorrentEvents::seedProgress, this, [&](const QString &, qint64 d, qint64 t) {
        ++progressEvents;
        QVERIFY(d <= t);
    });
    QVERIFY2(a.be->seedLocalFile(src, &err), qPrintable(err));
    QVERIFY(a.be->seedLocalFile(src, &err));   // in flight → no second hash job
    QVERIFY(QTest::qWaitFor([&] { return !a.seeded.isEmpty(); }, 60000));
    const QString id = a.seeded.begin().value();
    QCOMPARE(id.size(), 40);
    QVERIFY(progressEvents >= 1);
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, 20000));
    QVERIFY2(QTest::qWaitFor([&] { return a.snap(id).state == mx::TransferState::Seeding; }, 5000), qPrintable(a.snap(id).statusText + QString::number(int(a.snap(id).state))));
    QVERIFY(QFileInfo::exists(a.profile + QStringLiteral("/bt/torrents/%1.torrent").arg(id)));
    // idempotent for an already-seeded path
    a.seeded.clear();
    QVERIFY(a.be->seedLocalFile(src, &err));
    QVERIFY(QTest::qWaitFor([&] { return a.seeded.value(QFileInfo(src).canonicalFilePath()) == id; }, 5000));
    QCOMPARE(a.be->torrents().size(), 1);

    // b fetches metadata from a (ut_metadata) through a bare magnet, then the data
    const QString dl = root + QStringLiteral("/b-dl");
    b.ctl->setRateLimits(8 * 1024 * 1024, 0);
    const QString bid = b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1&dn=x").arg(id), {}, dl, false, {}, &err);
    QCOMPARE(bid, id);
    QCOMPARE(b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1").arg(id), {}, dl, false, {}, &err), id); // duplicate
    QCOMPARE(b.be->torrents(), QStringList{id});
    QVERIFY(b.be->pieceHash(id, 0).isEmpty());   // no metadata yet
    b.ctl->addPeer(id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.metadata.contains(id); }, 20000));
    const mx::TorrentSnapshot s0 = b.snap(id);
    QVERIFY(s0.hasMetadata);
    QCOMPARE(s0.files.size(), 1);
    QCOMPARE(s0.files.first().size, QFileInfo(src).size());
    QCOMPARE(b.be->pieceHash(id, 0), a.be->pieceHash(id, 0));
    QCOMPARE(b.be->pieceHash(id, 0).size(), 20);
    QCOMPARE(b.be->pieceHash(id, 0), QCryptographicHash::hash(readRange(src, 0, s0.pieceLength), QCryptographicHash::Sha1));
    QVERIFY(b.be->pieceHash(id, s0.numPieces).isEmpty());

    QList<qint64> changedAt;
    QElapsedTimer clock;
    clock.start();
    connect(b.ev, &mx::TorrentEvents::torrentChanged, this, [&](const QString &i) {
        if (i == id)
            changedAt << clock.elapsed();
    });
    bool sawTransfer = false;
    QVERIFY(QTest::qWaitFor([&] {
        const mx::TorrentSnapshot s = b.snap(id);
        if (s.state == mx::TransferState::Transferring && !s.sources.isEmpty())
            sawTransfer = true;
        return b.finished.contains(id);
    }, 120000));
    const mx::TorrentSnapshot s = b.snap(id);
    QVERIFY(s.finished);
    QCOMPARE(s.totalDone, s.totalSize);
    QCOMPARE(s.have.count(true), s.numPieces);
    QCOMPARE(QSet<int>(b.done[id].cbegin(), b.done[id].cend()).size(), s.numPieces);
    QVERIFY(b.failed[id].isEmpty());
    QCOMPARE(sha1File(dl + QStringLiteral("/octomx-test-32M.bin")), sha1File(src));
    qInfo("download ok: %d pieces of %d bytes, sawTransfer=%d", s.numPieces, s.pieceLength, int(sawTransfer));
    QVERIFY(changedAt.size() >= 2);
    for (int i = 1; i < changedAt.size(); ++i)
        QVERIFY2(changedAt[i] - changedAt[i - 1] >= 950, "torrentChanged more often than 1/s");
    qInfo("torrentChanged %d times during the download (>= 950 ms apart)", int(changedAt.size()));

    // a reported b as an upload (peer + bytes)
    QVERIFY(QTest::qWaitFor([&] { return !a.uploads.isEmpty(); }, 5000));
    const mx::TransferInfo up = a.uploads.begin().value();
    QVERIFY(up.isUpload);
    QCOMPARE(up.peer.net, mx::Net::BitTorrent);
    QVERIFY(up.peer.address.startsWith(QLatin1String("127.0.0.1:")));
    QVERIFY(up.done > 0);
    qInfo("upload row: %s peer=%s client=%s bytes=%lld", qPrintable(up.id), qPrintable(up.peer.address),
          qPrintable(up.peer.name), up.done);
    // [core-5] the row ends with the real byte count and a finished state, not "Complete 0 of ...":
    // "Complete" when b is known to have finished, "Disconnected" when it left before our last
    // look (once a second) could tell (two seeds drop their link at once on a fast LAN)
    const auto ended = [&] {
        const mx::TransferState st = a.uploads.value(up.id).state;
        return st == mx::TransferState::Completed || st == mx::TransferState::Cancelled;
    };
    QVERIFY2(QTest::qWaitFor(ended, 40000), qPrintable(a.uploads.value(up.id).statusText));
    const mx::TransferInfo fin = a.uploads.value(up.id);
    QVERIFY2(fin.statusText == QStringLiteral("Complete") || fin.statusText == QStringLiteral("Disconnected"), qPrintable(fin.statusText));
    qInfo("upload row ended: %s, %lld of %lld bytes", qPrintable(fin.statusText), fin.done, s.totalSize);
    // the bytes of the last look before b left (refreshed once a second): most of the file
    QVERIFY2(fin.done >= s.totalSize / 2, qPrintable(QStringLiteral("%1 of %2").arg(fin.done).arg(s.totalSize)));
    QVERIFY(fin.done >= up.done);
    QCOMPARE(fin.rateUpBps, 0);

    // status
    const mx::NetworkStatus st = b.plugin->status();
    QCOMPARE(st.net, mx::Net::BitTorrent);
    QCOMPARE(st.state, mx::ConnState::Connected);
    QVERIFY(st.listenPort > 0);
    QVERIFY(st.statusText.contains(QLatin1String("1 torrent")) && !st.statusText.contains(QLatin1String("1 torrents")));   // [core-5] singular for one
}

void TstBtTransfer::multiFileWantedPauseResumeRemove()
{
    const QString root = freshDir(QStringLiteral("transfer2"));
    const QString bundle = root + QStringLiteral("/share/Bundle");
    makeFile(bundle + QStringLiteral("/one.bin"), 5 * 1024 * 1024 + 7, 11);
    makeFile(bundle + QStringLiteral("/sub/two.bin"), 3 * 1024 * 1024 + 3, 12);
    makeFile(bundle + QStringLiteral("/three.bin"), 7 * 1024 * 1024 + 1, 13);
    const QByteArray tor = makeTorrent(bundle, 256 * 1024);
    const QString id = infoHashOf(tor);
    QVERIFY(!id.isEmpty());

    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"), /*limitLan*/ true);
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    QString err;
    // seeder: existing data is found by the initial check
    QCOMPARE(a.be->addTorrent(QString(), tor, root + QStringLiteral("/share"), false, {}, &err), id);
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).finished; }, 30000));

    // downloader: only one.bin and three.bin, start paused
    const QString dl = root + QStringLiteral("/b-dl");
    // resolve file indexes by name (add_files order is OS dependent)
    lt::error_code ec;
    const lt::add_torrent_params parsed = lt::load_torrent_buffer(lt::span<char const>(tor.constData(), tor.size()), ec, lt::load_torrent_limits{});
    QVERIFY(parsed.ti);
    const lt::torrent_info &ti = *parsed.ti;
    int iOne = -1, iTwo = -1, iThree = -1;
    for (int i = 0; i < ti.num_files(); ++i) {
        const QString p = QString::fromStdString(ti.layout().file_path(lt::file_index_t(i)));
        if (p.endsWith(QLatin1String("one.bin")))
            iOne = i;
        else if (p.endsWith(QLatin1String("two.bin")))
            iTwo = i;
        else if (p.endsWith(QLatin1String("three.bin")))
            iThree = i;
    }
    QVERIFY(iOne >= 0 && iTwo >= 0 && iThree >= 0);
    QCOMPARE(b.be->addTorrent(QString(), tor, dl, true, {iOne, iThree}, &err), id);
    {
        const mx::TorrentSnapshot s = b.snap(id);
        QVERIFY(s.paused);
        QCOMPARE(s.state, mx::TransferState::Paused);
        QCOMPARE(s.files.size(), 3);
        QCOMPARE(s.files[iTwo].priority, 0);
        QVERIFY(s.files[iOne].priority > 0);
        QCOMPARE(s.totalSize, s.files[iOne].size + s.files[iThree].size);
    }
    // [eng-1] the add writes its .torrent, resume data and record synced ([safe-1]) before libtorrent tells it is
    // added: more than 5 s while other programs wrote to the disk. The bound only catches a hang
    QVERIFY(QTest::qWaitFor([&] { return b.added.contains(id); }, 60000));
    b.ctl->addPeer(id, a.endpoint());
    QTest::qWait(2500);
    QCOMPARE(b.snap(id).totalDone, 0);   // paused → nothing moves
    QVERIFY(b.snap(id).paused);

    // resume slowly, pause in the middle, resume again
    b.ctl->setRateLimits(1500 * 1024, 0);
    b.be->resumeTorrent(id);
    b.ctl->addPeer(id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.snap(id).totalDone > 2 * 1024 * 1024; }, 30000));
    QVERIFY(!b.snap(id).finished);
    b.be->pauseTorrent(id);
    QVERIFY(QTest::qWaitFor([&] { return b.snap(id).paused && b.snap(id).rateDownBps == 0; }, 5000));
    QTest::qWait(1500);
    const qint64 atPause = b.snap(id).totalDone;
    QTest::qWait(2000);
    QCOMPARE(b.snap(id).totalDone, atPause);
    QCOMPARE(b.snap(id).state, mx::TransferState::Paused);
    b.ctl->setRateLimits(0, 0);
    b.be->resumeTorrent(id);
    b.ctl->addPeer(id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.finished.contains(id); }, 60000));
    QCOMPARE(sha1File(dl + QStringLiteral("/Bundle/one.bin")), sha1File(bundle + QStringLiteral("/one.bin")));
    QCOMPARE(sha1File(dl + QStringLiteral("/Bundle/three.bin")), sha1File(bundle + QStringLiteral("/three.bin")));
    QVERIFY(sha1File(dl + QStringLiteral("/Bundle/sub/two.bin")) != sha1File(bundle + QStringLiteral("/sub/two.bin")));
    QVERIFY(b.snap(id).finished);
    QVERIFY(b.snap(id).files[iTwo].done < b.snap(id).files[iTwo].size);

    // now want everything → unfinished again, then finished with all three files
    b.finished.clear();
    b.be->setWantedFiles(id, {iOne, iTwo, iThree});
    {
        const bool ok = QTest::qWaitFor([&] { return !b.snap(id).finished || b.finished.contains(id); }, 10000);
        const mx::TorrentSnapshot s = b.snap(id);
        QStringList fp;
        for (const mx::TorrentFile &f : s.files)
            fp << QStringLiteral("%1:%2/%3").arg(f.priority).arg(f.done).arg(f.size);
        QVERIFY2(ok, qPrintable(QStringLiteral("state=%1 '%2' err='%3' files %4").arg(int(s.state)).arg(s.statusText, s.errorText, fp.join(QLatin1Char(' ')))));
    }
    b.ctl->addPeer(id, a.endpoint());
    const bool fin2 = QTest::qWaitFor([&] { return b.finished.contains(id); }, 30000);
    if (!fin2) {
        const mx::TorrentSnapshot s = b.snap(id);
        qWarning("b: state=%d '%s' done=%lld/%lld peers=%d seeds=%d srcs=%d", int(s.state), qPrintable(s.statusText),
                 s.totalDone, s.totalSize, s.peers, s.seeds, int(s.sources.size()));
        const mx::TorrentSnapshot sa = a.snap(id);
        qWarning("a: state=%d '%s' peers=%d", int(sa.state), qPrintable(sa.statusText), sa.peers);
    }
    QVERIFY(fin2);
    QCOMPARE(sha1File(dl + QStringLiteral("/Bundle/sub/two.bin")), sha1File(bundle + QStringLiteral("/sub/two.bin")));
    QCOMPARE(b.snap(id).totalSize, ti.total_size());

    // priority + recheck + reannounce must not break anything
    b.be->setTorrentPriority(id, 1);
    b.be->reannounce(id);
    b.be->recheck(id);
    QVERIFY(QTest::qWaitFor([&] { return b.snap(id).finished && b.snap(id).state != mx::TransferState::Verifying; }, 30000));
    QCOMPARE(b.snap(id).have.count(true), ti.num_pieces());

    // remove with files
    b.be->removeTorrent(id, true);
    QVERIFY(b.be->torrents().isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return b.removed.contains(id); }, 10000));
    QVERIFY(QTest::qWaitFor([&] { return !QFileInfo::exists(dl + QStringLiteral("/Bundle/one.bin")); }, 10000));
    QVERIFY(!QFileInfo::exists(b.profile + QStringLiteral("/bt/torrents/%1.fastresume").arg(id)));
    QVERIFY(!QFileInfo::exists(b.profile + QStringLiteral("/bt/torrents/%1.json").arg(id)));
    // remove without files keeps the data
    a.be->removeTorrent(id, false);
    QVERIFY(QTest::qWaitFor([&] { return a.removed.contains(id); }, 10000));
    QVERIFY(QFileInfo::exists(bundle + QStringLiteral("/one.bin")));
}

// minimal one-shot HTTP server for the .torrent
class TinyHttp : public QTcpServer {
public:
    QByteArray body;
    TinyHttp()
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = nextPendingConnection()) {
                connect(s, &QTcpSocket::readyRead, s, [this, s] {
                    const QByteArray req = s->readAll();
                    if (!req.contains("\r\n\r\n"))
                        return;
                    if (req.startsWith("GET /none")) {
                        s->write("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
                        s->disconnectFromHost();
                        return;
                    }
                    s->write("HTTP/1.1 200 OK\r\nContent-Type: application/x-bittorrent\r\nConnection: close\r\nContent-Length: "
                             + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    s->disconnectFromHost();
                });
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });
    }
};

void TstBtTransfer::addFromHttpUrl()
{
    const QString root = freshDir(QStringLiteral("transfer3"));
    makeFile(root + QStringLiteral("/share/small.bin"), 600 * 1024, 21);
    TinyHttp http;
    http.body = makeTorrent(root + QStringLiteral("/share/small.bin"), 64 * 1024);
    QVERIFY(http.listen(QHostAddress::LocalHost));
    const QString id = infoHashOf(http.body);
    Node b(root + QStringLiteral("/b"));
    b.create();
    QVERIFY(b.start());
    QString added, failed;
    connect(b.ev, &mx::BitTorrentEvents::urlTorrentAdded, this, [&](const QString &, const QString &i) { added = i; });
    connect(b.ev, &mx::BitTorrentEvents::urlTorrentFailed, this, [&](const QString &, const QString &e) { failed = e; });
    QString err = QStringLiteral("x");
    const QString url = QStringLiteral("http://127.0.0.1:%1/file.torrent").arg(http.serverPort());
    QVERIFY(b.be->addTorrent(url, {}, root + QStringLiteral("/dl"), true, {}, &err).isEmpty());
    QVERIFY(err.isEmpty());   // pending
    QVERIFY(QTest::qWaitFor([&] { return !added.isEmpty() || !failed.isEmpty(); }, 15000));
    QVERIFY2(failed.isEmpty(), qPrintable(failed));
    QCOMPARE(added, id);
    QVERIFY(b.be->snapshot(id).hasMetadata);
    QVERIFY(b.be->snapshot(id).paused);
    // bad URL fails cleanly
    added.clear();
    QVERIFY(b.be->addTorrent(QStringLiteral("http://127.0.0.1:%1/none.torrent").arg(http.serverPort()), {}, QString(), false, {}, &err).isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return !failed.isEmpty(); }, 15000));
    // garbage bytes fail synchronously
    QVERIFY(b.be->addTorrent(QString(), QByteArray("not a torrent"), QString(), false, {}, &err).isEmpty());
    QVERIFY(!err.isEmpty());
    // local .torrent path
    const QString tf = root + QStringLiteral("/x.torrent");
    {
        QFile f(tf);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(http.body);
    }
    QCOMPARE(b.be->addTorrent(tf, {}, QString(), true, {}, &err), id);   // duplicate by path
}

// [maps-618] a web server for the .torrent fetch: /to?u=<url> redirects there (302), anything else is `body`; it counts
// what it was asked
class HopHttp : public QTcpServer {
public:
    QByteArray body;
    int asked = 0;
    HopHttp()
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = nextPendingConnection()) {
                connect(s, &QTcpSocket::readyRead, s, [this, s] {
                    const QByteArray req = s->readAll();
                    if (!req.contains("\r\n\r\n"))
                        return;
                    ++asked;
                    const QUrl target(QString::fromLatin1("http://x" + req.split(' ').value(1)));
                    if (target.path() == QLatin1String("/to")) {
                        const QByteArray to = QUrlQuery(target).queryItemValue(QStringLiteral("u"), QUrl::FullyDecoded).toLatin1();
                        s->write("HTTP/1.1 302 Found\r\nLocation: " + to + "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
                    } else {
                        s->write("HTTP/1.1 200 OK\r\nContent-Type: application/x-bittorrent\r\nConnection: close\r\nContent-Length: "
                                 + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    }
                    s->disconnectFromHost();
                });
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(serverPort()); }
};

// [maps-618] the .torrent fetch of a link (a result's torrentUrl): a redirect from the internet into this computer or
// its network is not followed, hop by hop, also to a name that resolves there; the add fails with the reason. From
// home to the internet and inside home it is followed as before. A second server stands for the internet
// (mx::netpolicy::setOutsideForTest())
void TstBtTransfer::aTorrentLinkIsNotSentHomeByTheInternet()
{
    const QString root = freshDir(QStringLiteral("transfer5"));
    makeFile(root + QStringLiteral("/share/home.bin"), 200 * 1024, 31);
    makeFile(root + QStringLiteral("/share/net.bin"), 200 * 1024, 32);
    HopHttp home, net;
    home.body = makeTorrent(root + QStringLiteral("/share/home.bin"), 64 * 1024);
    net.body = makeTorrent(root + QStringLiteral("/share/net.bin"), 64 * 1024);
    QVERIFY(home.listen(QHostAddress::LocalHost) && net.listen(QHostAddress::LocalHost));
    const QString netPort = QString::number(net.serverPort());
    mx::netpolicy::setOutsideForTest({QStringLiteral("127.0.0.1:") + netPort, QStringLiteral("[::1]:") + netPort, QStringLiteral("localhost")});
    const auto unmark = qScopeGuard([] { mx::netpolicy::setOutsideForTest({}); });
    Node b(root + QStringLiteral("/b"));
    b.create();
    QVERIFY(b.start());
    QHash<QString, QString> added, failed;
    connect(b.ev, &mx::BitTorrentEvents::urlTorrentAdded, this, [&](const QString &u, const QString &i) { added.insert(u, i); });
    connect(b.ev, &mx::BitTorrentEvents::urlTorrentFailed, this, [&](const QString &u, const QString &e) { failed.insert(u, e); });
    auto via = [](const QString &server, const QString &to) { return server + QStringLiteral("/to?u=") + QString::fromLatin1(QUrl::toPercentEncoding(to)); };
    auto fetch = [&](const QString &url) {
        QString err;
        b.be->addTorrent(url, {}, root + QStringLiteral("/dl"), true, {}, &err);
        return QTest::qWaitFor([&] { return added.contains(url) || failed.contains(url); }, 15000);
    };
    const QString reason = QStringLiteral("Redirected from the internet to this computer or its network: refused");
    const QString homeByName = QStringLiteral("http://localhost:%1/t.torrent").arg(home.serverPort());
    for (const QString &url : {via(net.base(), home.base() + QStringLiteral("/t.torrent")),                         // out, home
                               via(net.base(), via(net.base(), home.base() + QStringLiteral("/t.torrent"))),      // out, out, home
                               via(net.base(), homeByName)}) {                                                   // a name that resolves home
        QVERIFY(fetch(url));
        QCOMPARE(failed.value(url), reason);
    }
    QCOMPARE(home.asked, 0);
    // home to the internet, inside home: followed
    const QString out = via(home.base(), net.base() + QStringLiteral("/t.torrent"));
    QVERIFY(fetch(out));
    QVERIFY2(!failed.contains(out), qPrintable(failed.value(out)));
    QCOMPARE(added.value(out), infoHashOf(net.body));
    const QString inside = via(home.base(), via(home.base(), home.base() + QStringLiteral("/t.torrent")));
    QVERIFY(fetch(inside));
    QVERIFY2(!failed.contains(inside), qPrintable(failed.value(inside)));
    QCOMPARE(added.value(inside), infoHashOf(home.body));
}

void TstBtTransfer::liveReconfigureAndServers()
{
    const QString root = freshDir(QStringLiteral("transfer4"));
    const QString profile = root + QStringLiteral("/n");
    {
        Node n(profile);
        n.create();
        QVERIFY(n.start());
        QCOMPARE(n.plugin->status().state, mx::ConnState::Connected);   // DHT off: listening is enough
        // live re-configuration: a new listen port is applied without restarting the plugin
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost));
        const int port = probe.serverPort();
        probe.close();
        n.settings.setValue(QString(mx::keys::bt::ListenPort), port);
        n.settings.setValue(QString(mx::keys::bt::MaxConnections), 50);
        QVERIFY2(QTest::qWaitFor([&] { return n.plugin->status().listenPort == port; }, 10000),
                 qPrintable(QString::number(n.plugin->status().listenPort)));
        // servers: bootstrap routers from the settings + user-added nodes/trackers (persisted)
        const QList<mx::ServerEntry> before = n.plugin->servers();
        QVERIFY(!before.isEmpty());
        n.plugin->addServer(QStringLiteral("192.0.2.7:6881"), QString());
        n.plugin->addServer(QStringLiteral("udp://tracker.example.invalid:1337/announce"), QString());
        QCOMPARE(n.plugin->servers().size(), before.size() + 2);
        // [6.17] Remove of a DHT bootstrap router (a row that is not the user's) takes it out of the setting, as in 6.16
        QString router;
        for (const mx::ServerEntry &e : before)
            if (!e.isStatic) router = e.id;
        QVERIFY(!router.isEmpty());
        n.plugin->removeServer(router);
        QCOMPARE(n.plugin->servers().size(), before.size() + 1);
        QVERIFY(!n.settings.value(QString(mx::keys::bt::DhtBootstrapNodes)).toStringList().contains(router));
        QVERIFY(!n.settings.value(QString(mx::keys::bt::DhtBootstrapNodes)).toStringList().isEmpty());
        n.plugin->stop();
        QCOMPARE(n.plugin->status().state, mx::ConnState::Disconnected);
    }
    Node m(profile);
    m.create();
    QStringList ids;
    for (const mx::ServerEntry &e : m.plugin->servers())
        ids << e.id;
    QVERIFY(ids.contains(QStringLiteral("192.0.2.7:6881")));
    QVERIFY(ids.contains(QStringLiteral("udp://tracker.example.invalid:1337/announce")));
    m.plugin->removeServer(QStringLiteral("192.0.2.7:6881"));
    QVERIFY(!QFile(profile + QStringLiteral("/bt/nodes.json")).open(QIODevice::ReadOnly)
            || !readRange(profile + QStringLiteral("/bt/nodes.json"), 0, 4096).contains("192.0.2.7"));
}

// [lt4-618] libtorrent counts how far it trusts a peer in a field of 4 bits ([-7, 7]); each piece the peer helped to pass
// adds one, up to 8 before the patch -trust-points (tools/patches), and 8 was kept as -8. A peer that had sent 8 to 15
// good pieces was then taken for one that sends bad data: left out of the resume data. Here one seed sends exactly the
// 10 pieces of the file that is wanted, of a torrent of 26
void TstBtTransfer::aSeedOfEightToFifteenPiecesIsKeptInTheResumeData()
{
    constexpr int kSmall = 64 * 1024;
    const QString root = freshDir(QStringLiteral("trust1"));
    const QString bundle = root + QStringLiteral("/share/Trust");
    makeFile(bundle + QStringLiteral("/a.bin"), 10 * kSmall, 21);
    makeFile(bundle + QStringLiteral("/b.bin"), 16 * kSmall, 22);
    const QByteArray tor = makeTorrent(bundle, kSmall);
    const QString id = infoHashOf(tor);
    const int iA = fileIndex(tor, QStringLiteral("a.bin"));
    QVERIFY(iA >= 0);

    Node s(root + QStringLiteral("/s")), d(root + QStringLiteral("/d"));
    s.create();
    d.create();
    QVERIFY(s.start());
    QVERIFY(d.start());
    QString err;
    QCOMPARE(s.be->addTorrent(QString(), tor, root + QStringLiteral("/share"), false, {}, &err), id);
    QVERIFY(QTest::qWaitFor([&] { return s.snap(id).finished; }, 30000));
    QCOMPARE(s.snap(id).numPieces, 26);

    const QString dl = root + QStringLiteral("/d-dl");
    QCOMPARE(d.be->addTorrent(QString(), tor, dl, false, {iA}, &err), id);
    d.ctl->addPeer(id, s.endpoint());
    QVERIFY2(QTest::qWaitFor([&] { return d.finished.contains(id); }, 60000), qPrintable(d.snap(id).statusText));
    QCOMPARE(QSet<int>(d.done[id].cbegin(), d.done[id].cend()).size(), 10);
    QVERIFY(d.failed[id].isEmpty());
    QCOMPARE(sha1File(dl + QStringLiteral("/Trust/a.bin")), sha1File(bundle + QStringLiteral("/a.bin")));

    // the resume data written once the wanted file is there holds its 10 pieces, and the seed they came from
    bool ok = false;
    QVERIFY(QTest::qWaitFor([&] { return resumeOf(d, id, &ok).have_pieces.count() == 10 && ok; }, 15000));
    const lt::add_torrent_params p = resumeOf(d, id, &ok);
    QVERIFY(ok);
    QStringList saved;
    for (const lt::tcp::endpoint &e : p.peers) saved << QStringLiteral("%1:%2").arg(QString::fromStdString(e.address().to_string())).arg(e.port());
    QVERIFY2(saved.contains(s.endpoint()), qPrintable(saved.join(QLatin1Char(' ')) + QStringLiteral(" (seed %1)").arg(s.endpoint())));
    QCOMPARE(int(p.banned_peers.size()), 0);
}

// [lt4-618] a piece that fails its check made up of the blocks of two peers: libtorrent takes two trust points from each
// and bans one whose points fall to -7. A good peer that had sent 8 good pieces had 8, kept as -8, and was banned for
// a piece another peer spoiled. Here p sends the 8 pieces of a.bin, then the first blocks of the piece of b.bin, slowly,
// and stops (paused); q, whose copy of that piece is spoiled, sends the rest
void TstBtTransfer::aGoodPeerInOneFailedPieceIsNotBanned()
{
    constexpr int kBlock = 16 * 1024;
    constexpr int kBig = 256 * 1024;   // 16 blocks
    const QString root = freshDir(QStringLiteral("trust2"));
    const QString bundle = root + QStringLiteral("/share/Trust");
    makeFile(bundle + QStringLiteral("/a.bin"), 8 * kBig, 31);
    makeFile(bundle + QStringLiteral("/b.bin"), kBig, 32);
    const QByteArray tor = makeTorrent(bundle, kBig);
    const QString id = infoHashOf(tor);
    const int iA = fileIndex(tor, QStringLiteral("a.bin")), iB = fileIndex(tor, QStringLiteral("b.bin"));
    QVERIFY(iA >= 0 && iB >= 0);
    const int spoiled = iB > iA ? 8 : 0;   // the piece of b.bin
    const QString qShare = root + QStringLiteral("/q-share");
    QDir().mkpath(qShare + QStringLiteral("/Trust"));
    for (const QString &f : {QStringLiteral("/Trust/a.bin"), QStringLiteral("/Trust/b.bin")})
        QVERIFY(QFile::copy(root + QStringLiteral("/share") + f, qShare + f));

    Node p(root + QStringLiteral("/p"), /*limitLan*/ true), q(root + QStringLiteral("/q"), /*limitLan*/ true), d(root + QStringLiteral("/d"));
    p.create();
    q.create();
    d.create();
    QVERIFY(p.start());
    QVERIFY(q.start());
    QVERIFY(d.start());
    QString err;
    QCOMPARE(p.be->addTorrent(QString(), tor, root + QStringLiteral("/share"), false, {}, &err), id);
    QCOMPARE(q.be->addTorrent(QString(), tor, qShare, false, {}, &err), id);
    QVERIFY(QTest::qWaitFor([&] { return p.snap(id).finished && q.snap(id).finished; }, 30000));
    // q's copy of the piece of b.bin is spoiled after its check: it still says it has it, and sends what its file holds
    {
        QFile f(qShare + QStringLiteral("/Trust/b.bin"));
        QVERIFY(f.open(QIODevice::ReadWrite));
        QByteArray all = f.readAll();
        for (char &c : all) c = char(c ^ 0x5A);
        QVERIFY(f.seek(0));
        QCOMPARE(f.write(all), qint64(all.size()));
    }
    q.ctl->setRateLimits(0, 2 * kBlock);   // slow enough to be paused before it sends the piece again alone

    // 8 good pieces from p: 8 trust points
    const QString dl = root + QStringLiteral("/d-dl");
    QCOMPARE(d.be->addTorrent(QString(), tor, dl, false, {iA}, &err), id);
    d.ctl->addPeer(id, p.endpoint());
    QVERIFY2(QTest::qWaitFor([&] { return d.finished.contains(id); }, 60000), qPrintable(d.snap(id).statusText));
    QCOMPARE(QSet<int>(d.done[id].cbegin(), d.done[id].cend()).size(), 8);
    QVERIFY(QTest::qWaitFor([&] { return p.snap(id).uploadedBytes >= 8 * kBig; }, 10000));

    // p sends the first blocks of the piece of b.bin, one a second, and is paused
    p.ctl->setRateLimits(0, kBlock);
    const qint64 before = p.snap(id).uploadedBytes;
    d.be->setWantedFiles(id, {iA, iB});
    QVERIFY(QTest::qWaitFor([&] { return p.snap(id).uploadedBytes >= before + 2 * kBlock; }, 20000));
    p.be->pauseTorrent(id);
    QVERIFY(QTest::qWaitFor([&] { return d.snap(id).seeds + d.snap(id).peers == 0; }, 20000));
    QVERIFY2(p.snap(id).uploadedBytes < before + kBig, "p sent the whole piece");

    // q sends the rest: the piece fails, and q is paused at once
    QObject guard;
    connect(d.ev, &mx::TorrentEvents::torrentPieceFailed, &guard, [&](const QString &i, int) { if (i == id) q.be->pauseTorrent(id); });
    d.ctl->addPeer(id, q.endpoint());
    QVERIFY2(QTest::qWaitFor([&] { return !d.failed[id].isEmpty(); }, 60000), qPrintable(d.snap(id).statusText));
    QCOMPARE(d.failed[id], QList<int>{spoiled});

    // the resume data written after it bans nobody: not p (8 - 2), not q (0 - 2), and a piece of two peers bans no one
    // of them for being its only source
    const QDateTime t0 = resumeTime(d, id);
    d.be->pauseTorrent(id);
    QVERIFY(QTest::qWaitFor([&] { return resumeTime(d, id) != t0; }, 15000));
    QTest::qWait(200);
    bool ok = false;
    const lt::add_torrent_params r = resumeOf(d, id, &ok);
    QVERIFY(ok);
    QStringList banned;
    for (const lt::tcp::endpoint &e : r.banned_peers) banned << QString::fromStdString(e.address().to_string());
    QVERIFY2(banned.isEmpty(), qPrintable(banned.join(QLatin1Char(' '))));
    QCOMPARE(d.failed[id], QList<int>{spoiled});
}

QTEST_GUILESS_MAIN(TstBtTransfer)
#include "tst_bt_transfer.moc"
