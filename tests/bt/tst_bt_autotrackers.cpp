// SPDX-License-Identifier: GPL-3.0-or-later
// [iss-4] Settings, "Trackers Added To Every Torrent" (bt/autoTrackers, bt/autoTrackerList): the box as it is pasted, and with a
// real libtorrent session and a small HTTP tracker on 127.0.0.1: every way of adding a torrent gets the list once, the torrents
// in the list get it when it is turned on or grows, never a private torrent, and a tracker removed by hand stays away.
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QSignalSpy>

#include "bt_test_util.h"

using namespace bttest;
using namespace mx;

namespace {
// answers every announce with no peers; notes the "k" of each
class HttpTracker : public QTcpServer {
public:
    QStringList asked;
    HttpTracker()
    {
        listen(QHostAddress::LocalHost);
        connect(this, &QTcpServer::newConnection, this, [this] {
            QTcpSocket *s = nextPendingConnection();
            connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            connect(s, &QTcpSocket::readyRead, this, [this, s] {
                const QString line = QString::fromLatin1(s->readAll()).section(QLatin1Char('\n'), 0, 0);
                asked << line.section(QStringLiteral("k="), 1).section(QLatin1Char('&'), 0, 0).section(QLatin1Char(' '), 0, 0);
                const QByteArray body = "d8:completei1e10:incompletei0e8:intervali1800e5:peers0:e";
                s->write("HTTP/1.0 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                s->disconnectFromHost();
            });
        });
    }
    QString url(const char *k) const { return QStringLiteral("http://127.0.0.1:%1/announce?k=%2").arg(serverPort()).arg(QLatin1String(k)); }
};

TorrentTrackers ask(Node &n, const QString &id)
{
    QSignalSpy spy(n.ev, &TorrentEvents::torrentTrackers);
    if (!n.be->requestTrackers(id) || !QTest::qWaitFor([&] { return !spy.isEmpty(); }, 10000)) return {};
    return spy.last().at(1).value<TorrentTrackers>();
}

// how often the torrent has this tracker (as a tracker URL, not as text)
int count(Node &n, const QString &id, const QString &url)
{
    int c = 0;
    for (const Tracker &t : ask(n, id).list) c += trackerKey(t.url) == trackerKey(url);
    return c;
}

int tierOf(Node &n, const QString &id, const QString &url)
{
    for (const Tracker &t : ask(n, id).list)
        if (trackerKey(t.url) == trackerKey(url)) return t.tier;
    return -1;
}

QString magnet(const QString &id, const QStringList &trackers)
{
    QString m = QStringLiteral("magnet:?xt=urn:btih:") + id;
    for (const QString &t : trackers) m += QStringLiteral("&tr=") + QString::fromLatin1(QUrl::toPercentEncoding(t));
    return m;
}

QByteArray torrentWith(const QString &file, const QStringList &tiers, bool priv)
{
    lt::create_torrent ct(lt::list_files(QDir::toNativeSeparators(file).toStdString()), 16384, lt::create_torrent::v1_only);
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(QFileInfo(file).absolutePath()).toStdString());
    ct.set_priv(priv);
    for (int i = 0; i < tiers.size(); ++i) ct.add_tracker(tiers.at(i).toStdString(), i);
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    return QByteArray(out.data(), int(out.size()));
}

// A peer that has nothing but the metadata of one torrent and hands it out (ut_metadata, BEP 9). libtorrent does not hand out
// the metadata of a private torrent itself, so this is how a magnet link of a private torrent gets its metadata in a test.
class MetadataPeer : public QTcpServer {
public:
    int served = 0;   // metadata pieces sent
    explicit MetadataPeer(const QByteArray &torrent)
    {
        lt::error_code ec;
        const lt::add_torrent_params atp = lt::load_torrent_buffer(lt::span<char const>(torrent.constData(), torrent.size()), ec, lt::load_torrent_limits{});
        const auto sec = atp.ti->info_section();
        m_info = QByteArray(sec.data(), int(sec.size()));
        m_hash = QByteArray(reinterpret_cast<const char *>(atp.ti->info_hashes().v1.data()), 20);
        listen(QHostAddress::LocalHost);
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                auto st = std::make_shared<State>();
                connect(s, &QTcpSocket::readyRead, this, [this, s, st] { read(s, *st); });
            }
        });
    }
    QString endpoint() const { return QStringLiteral("127.0.0.1:%1").arg(serverPort()); }

private:
    struct State {
        QByteArray buf;
        bool shaken = false;
        int peerExt = 0;
    };
    static void send(QTcpSocket *s, const QByteArray &msg)
    {
        const quint32 n = quint32(msg.size());
        const char len[4] = {char(n >> 24), char(n >> 16), char(n >> 8), char(n)};
        s->write(QByteArray(len, 4) + msg);
    }
    static int number(const QByteArray &b, const QByteArray &after)
    {
        const int at = int(b.indexOf(after));
        return at < 0 ? -1 : b.mid(at + after.size()).split('e').value(0).toInt();
    }
    void read(QTcpSocket *s, State &st)
    {
        st.buf += s->readAll();
        if (!st.shaken) {
            if (st.buf.size() < 68) return;
            if (st.buf.at(0) != 19) { s->abort(); return; }   // an encrypted handshake: the test turns encryption off
            st.buf.remove(0, 68);
            st.shaken = true;
            QByteArray reserved(8, '\0');
            reserved[5] = 0x10;   // the extension protocol
            s->write(QByteArray(1, char(19)) + "BitTorrent protocol" + reserved + m_hash + "-XX0001-abcdefghijkl");
            send(s, QByteArray(1, char(20)) + QByteArray(1, '\0') + "d1:md11:ut_metadatai3ee13:metadata_sizei" + QByteArray::number(m_info.size()) + "ee");
        }
        while (st.buf.size() >= 4) {
            const quint32 len = quint32(quint8(st.buf[0])) << 24 | quint32(quint8(st.buf[1])) << 16 | quint32(quint8(st.buf[2])) << 8 | quint8(st.buf[3]);
            if (quint32(st.buf.size()) < 4 + len) return;
            const QByteArray msg = st.buf.mid(4, int(len));
            st.buf.remove(0, int(4 + len));
            if (msg.size() < 2 || msg.at(0) != 20) continue;
            const QByteArray body = msg.mid(2);
            if (msg.at(1) == 0) {
                st.peerExt = number(body, "11:ut_metadatai");
            } else if (msg.at(1) == 3 && st.peerExt > 0 && number(body, "8:msg_typei") == 0) {
                const int piece = number(body, "5:piecei");
                const QByteArray data = m_info.mid(piece * 16384, 16384);
                send(s, QByteArray(1, char(20)) + QByteArray(1, char(st.peerExt)) + "d8:msg_typei1e5:piecei" + QByteArray::number(piece) + "e10:total_sizei"
                            + QByteArray::number(m_info.size()) + "ee" + data);
                ++served;
            }
        }
    }
    QByteArray m_info, m_hash;
};

void autoList(Node &n, bool on, const QStringList &lines)
{
    n.settings.setValue(QString(keys::bt::AutoTrackers), on);
    n.settings.setValue(QString(keys::bt::AutoTrackerList), lines.join(QLatin1Char('\n')));
}
} // namespace

class TstBtAutoTrackers : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { registerMetaTypes(); }
    void pastedBox();
    void newTorrentsGetThemOnce();
    void magnetGetsThemWithItsMetadata();
    void existingTorrentsWhenTurnedOn();
    void listGrowsNothingTwice();
    void privateTorrentsNever();
    void removedByHandStaysAway();
};

// the box: one per line, ";" and blanks between trackers, blank lines, junk, the same tracker twice
void TstBtAutoTrackers::pastedBox()
{
    const AutoTrackers r = autoTrackersFromText(QStringLiteral(
        "\r\n  udp://tracker.example.org:1337/announce  \r\n\r\n"
        "Open trackers, updated daily:\n"
        "http://a.example/announce; https://b.example:8443/announce;udp://c.example:6969\n"
        "HTTP://A.EXAMPLE:80/announce/\n"          // a.example again, written otherwise
        "udp://tracker.example.org:1337\n"         // the same as the first (udp: /announce is not part of it)
        "wss://tracker.example.org\tftp://d.example/x udp://no-port.example\n"
        "\n"));
    QCOMPARE(r.urls, (QStringList{QStringLiteral("udp://tracker.example.org:1337/announce"), QStringLiteral("http://a.example/announce"),
                                  QStringLiteral("https://b.example:8443/announce"), QStringLiteral("udp://c.example:6969"),
                                  QStringLiteral("wss://tracker.example.org")}));
    QCOMPARE(r.ignored, 4 + 2);   // "Open" "trackers," "updated" "daily:"; ftp://, udp:// without a port ([wt-617] wss:// is a tracker)
    QCOMPARE(r.twice, 2);
    const AutoTrackers none = autoTrackersFromText(QStringLiteral(" \n\n;;\t\n"));
    QVERIFY(none.urls.isEmpty());
    QCOMPARE(none.ignored, 0);
    QCOMPARE(autoTrackersFromText(QStringLiteral("UDP://Tracker.Example.org:1337")).urls, QStringList{QStringLiteral("udp://Tracker.Example.org:1337")});
}

// a .torrent file and a torrent made by sharing a file: the list at once, after the torrent's own tiers, each once;
// a real announce reaches the tracker that is only in the list
void TstBtAutoTrackers::newTorrentsGetThemOnce()
{
    const QString root = freshDir(QStringLiteral("autotrackers1"));
    const QString src = root + QStringLiteral("/src/Big Buck Bunny.bin");
    makeFile(src, 100000, 11);
    HttpTracker http;
    const QString own0 = QStringLiteral("udp://127.0.0.1:9/own0"), own1 = QStringLiteral("udp://127.0.0.1:9/own1");
    const QByteArray tor = torrentWith(src, {own0, own1}, false);
    const QString id = infoHashOf(tor);
    QString err;
    Node n(root + QStringLiteral("/p"));
    n.create();
    autoList(n, true, {http.url("auto"), QStringLiteral("HTTP://127.0.0.1:%1/announce/?k=auto").arg(http.serverPort()),   // the same twice
                       QStringLiteral("UDP://127.0.0.1:9/own1/"),   // the torrent has it already
                       QStringLiteral("not a tracker")});
    QVERIFY(n.start());
    QCOMPARE(n.be->addTorrent(QString(), tor, root + QStringLiteral("/src"), false, {}, &err), id);
    QTRY_COMPARE_WITH_TIMEOUT(count(n, id, http.url("auto")), 1, 10000);
    QCOMPARE(count(n, id, own1), 1);
    QCOMPARE(ask(n, id).list.size(), 3);
    QCOMPARE(tierOf(n, id, own0), 0);
    QCOMPARE(tierOf(n, id, own1), 1);
    QCOMPARE(tierOf(n, id, http.url("auto")), 2);   // a tier of its own after the torrent's own ones
    QTRY_VERIFY_WITH_TIMEOUT(http.asked.contains(QStringLiteral("auto")), 15000);

    // shared as a torrent (Library, "share as torrent")
    const QString mine = root + QStringLiteral("/share/Debian netinst.iso");
    makeFile(mine, 70000, 12);
    QVERIFY2(n.be->seedLocalFile(mine, &err), qPrintable(err));
    QTRY_VERIFY_WITH_TIMEOUT(n.seeded.contains(QFileInfo(mine).canonicalFilePath()), 20000);
    const QString seedId = n.seeded.value(QFileInfo(mine).canonicalFilePath());
    QTRY_COMPARE_WITH_TIMEOUT(count(n, seedId, http.url("auto")), 1, 10000);
    QCOMPARE(ask(n, seedId).list.size(), 2);   // and udp://127.0.0.1:9/own1, which this one does not have
    QCOMPARE(count(n, seedId, own1), 1);
    // added again (a search finds it): nothing twice
    n.be->addTorrent(magnet(id, {http.url("auto"), own0}), {}, root, false, {}, &err);
    QTest::qWait(500);
    QCOMPARE(count(n, id, http.url("auto")), 1);
    QCOMPARE(ask(n, id).list.size(), 3);
}

// a magnet link: nothing before its metadata (it could be private), then the list, once
void TstBtAutoTrackers::magnetGetsThemWithItsMetadata()
{
    const QString root = freshDir(QStringLiteral("autotrackers2"));
    const QString src = root + QStringLiteral("/src/Big Buck Bunny.bin");
    makeFile(src, 300000, 13);
    const QByteArray tor = makeTorrent(src, 16384);
    const QString id = infoHashOf(tor);
    const QString own = QStringLiteral("udp://127.0.0.1:9/own"), extra = QStringLiteral("udp://127.0.0.1:9/extra"),
                  every = QStringLiteral("udp://127.0.0.1:9/every");
    QString err;
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QCOMPARE(a.be->addTorrent(QString(), tor, root + QStringLiteral("/src"), false, {}, &err), id);
    Node b(root + QStringLiteral("/b"));
    b.create();
    b.settings.setValue(QString(keys::bt::ExtraTrackers), QStringList{extra});
    autoList(b, true, {every});
    QVERIFY(b.start());
    QTest::qWait(600);   // the settings are read again
    QCOMPARE(b.be->addTorrent(magnet(id, {own}), {}, root + QStringLiteral("/dl"), false, {}, &err), id);
    QTest::qWait(500);
    QVERIFY(!b.snap(id).hasMetadata);
    QCOMPARE(count(b, id, every), 0);
    QCOMPARE(count(b, id, own), 1);
    QCOMPARE(count(b, id, extra), 1);
    b.ctl->addPeer(id, a.endpoint());
    QTRY_VERIFY_WITH_TIMEOUT(b.snap(id).hasMetadata, 30000);
    QTRY_COMPARE_WITH_TIMEOUT(count(b, id, every), 1, 10000);
    QCOMPARE(ask(b, id).list.size(), 3);
    QVERIFY(tierOf(b, id, every) > tierOf(b, id, extra));
    QVERIFY(tierOf(b, id, extra) > tierOf(b, id, own));
}

// the torrents in the list: when it is turned on (and not before), and again at the next start
void TstBtAutoTrackers::existingTorrentsWhenTurnedOn()
{
    const QString root = freshDir(QStringLiteral("autotrackers3"));
    HttpTracker http;
    const QString src = root + QStringLiteral("/src/Big Buck Bunny.bin");
    makeFile(src, 100000, 14);
    const QByteArray tor = torrentWith(src, {QStringLiteral("udp://127.0.0.1:9/own")}, false);
    const QString tid = infoHashOf(tor);
    QString err;
    {
        Node n(root + QStringLiteral("/p"));
        n.create();
        autoList(n, false, {http.url("auto")});   // written, but off
        QVERIFY(n.start());
        QCOMPARE(n.be->addTorrent(QString(), tor, root + QStringLiteral("/src"), false, {}, &err), tid);
        QTest::qWait(1000);
        QCOMPARE(count(n, tid, http.url("auto")), 0);
        QVERIFY(!http.asked.contains(QStringLiteral("auto")));
        n.settings.setValue(QString(keys::bt::AutoTrackers), true);
        QTRY_COMPARE_WITH_TIMEOUT(count(n, tid, http.url("auto")), 1, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(http.asked.contains(QStringLiteral("auto")), 15000);
        // turned off: they stay where they are
        n.settings.setValue(QString(keys::bt::AutoTrackers), false);
        QTest::qWait(1000);
        QCOMPARE(count(n, tid, http.url("auto")), 1);
        n.plugin->stop();
    }
    {   // turned on while OctoMX was closed, a new list: the next start
        Node n(root + QStringLiteral("/p"));
        autoList(n, true, {http.url("auto"), http.url("next")});
        n.create();
        QVERIFY(n.start());
        QTRY_COMPARE_WITH_TIMEOUT(count(n, tid, http.url("next")), 1, 10000);
        QCOMPARE(count(n, tid, http.url("auto")), 1);
        QCOMPARE(ask(n, tid).list.size(), 3);
        n.plugin->stop();
    }
}

// the list grows (OK / Apply of the box): the new ones only, a tracker written otherwise is the same tracker
void TstBtAutoTrackers::listGrowsNothingTwice()
{
    const QString root = freshDir(QStringLiteral("autotrackers4"));
    const QString src = root + QStringLiteral("/src/Big Buck Bunny.bin");
    makeFile(src, 100000, 15);
    const QString own = QStringLiteral("http://127.0.0.1:9/announce"), one = QStringLiteral("udp://127.0.0.1:9/one"),
                  two = QStringLiteral("udp://127.0.0.1:9/two");
    const QByteArray tor = torrentWith(src, {own}, false);
    const QString id = infoHashOf(tor);
    QString err;
    Node n(root + QStringLiteral("/p"));
    n.create();
    autoList(n, true, {one});
    QVERIFY(n.start());
    QCOMPARE(n.be->addTorrent(QString(), tor, root + QStringLiteral("/src"), true, {}, &err), id);
    QTRY_COMPARE_WITH_TIMEOUT(count(n, id, one), 1, 10000);
    QCOMPARE(ask(n, id).list.size(), 2);
    // the same ones written otherwise, and one new
    n.settings.setValue(QString(keys::bt::AutoTrackerList),
                        QStringLiteral("UDP://127.0.0.1:9/one/\nHTTP://127.0.0.1:9/announce/; %1\nhttp://127.0.0.1:80/x junk").arg(two));
    QTRY_COMPARE_WITH_TIMEOUT(count(n, id, two), 1, 10000);
    QTest::qWait(500);
    const TorrentTrackers t = ask(n, id);
    QCOMPARE(count(n, id, one), 1);
    QCOMPARE(count(n, id, own), 1);
    QCOMPARE(t.list.size(), 4);   // own, one, two, http://127.0.0.1:80/x
    QCOMPARE(tierOf(n, id, one), 1);   // after the torrent's own
    QCOMPARE(tierOf(n, id, two), 2);   // after the last one
}

// never a private torrent: a .torrent file, a magnet link whose metadata says private, turned on later
void TstBtAutoTrackers::privateTorrentsNever()
{
    const QString root = freshDir(QStringLiteral("autotrackers5"));
    const QString src = root + QStringLiteral("/src/Big Buck Bunny.bin");
    makeFile(src, 300000, 16);
    const QString members = QStringLiteral("udp://127.0.0.1:9/members"), every = QStringLiteral("udp://127.0.0.1:9/every"),
                  fromLink = QStringLiteral("udp://127.0.0.1:9/link");
    const QByteArray tor = torrentWith(src, {members}, true);
    const QString id = infoHashOf(tor);
    QString err;
    {
        Node n(root + QStringLiteral("/p"));
        n.create();
        autoList(n, true, {every});
        QVERIFY(n.start());
        QCOMPARE(n.be->addTorrent(QString(), tor, root + QStringLiteral("/src"), false, {}, &err), id);
        QTest::qWait(1000);
        TorrentTrackers t = ask(n, id);
        QVERIFY(t.isPrivate);
        QCOMPARE(t.list.size(), 1);
        n.settings.setValue(QString(keys::bt::AutoTrackerList), every + QStringLiteral("\nudp://127.0.0.1:9/more"));
        QTest::qWait(1200);
        QCOMPARE(ask(n, id).list.size(), 1);
        QCOMPARE(count(n, id, members), 1);
        // the magnet link of the same torrent, at another node: its own tracker yes, the list no
        MetadataPeer peer(tor);
        Node b(root + QStringLiteral("/b"));
        b.create();
        b.settings.setValue(QString(keys::bt::Encryption), QStringLiteral("disabled"));
        autoList(b, true, {every});
        QVERIFY(b.start());
        QTest::qWait(600);
        QCOMPARE(b.be->addTorrent(magnet(id, {fromLink}), {}, root + QStringLiteral("/dl"), false, {}, &err), id);
        QTest::qWait(500);
        QCOMPARE(count(b, id, every), 0);
        b.ctl->addPeer(id, peer.endpoint());
        QTRY_VERIFY_WITH_TIMEOUT(b.snap(id).hasMetadata, 30000);
        QVERIFY(peer.served > 0);
        QTest::qWait(1000);
        t = ask(b, id);
        QVERIFY(t.isPrivate);
        QCOMPARE(count(b, id, every), 0);
        QCOMPARE(count(b, id, fromLink), 1);
        b.plugin->stop();
        n.plugin->stop();
    }
    Node n(root + QStringLiteral("/p"));
    n.create();
    autoList(n, true, {every});
    QVERIFY(n.start());
    QTest::qWait(1000);
    QCOMPARE(ask(n, id).list.size(), 1);
}

// Edit Trackers removed one of them: not again when the list changes, not after a restart of the plugin
void TstBtAutoTrackers::removedByHandStaysAway()
{
    const QString root = freshDir(QStringLiteral("autotrackers6"));
    const QString src = root + QStringLiteral("/src/Big Buck Bunny.bin");
    makeFile(src, 100000, 17);
    const QString own = QStringLiteral("udp://127.0.0.1:9/own"), keep = QStringLiteral("udp://127.0.0.1:9/keep"),
                  drop = QStringLiteral("udp://127.0.0.1:9/drop"), later = QStringLiteral("udp://127.0.0.1:9/later");
    const QByteArray tor = torrentWith(src, {own}, false);
    const QString id = infoHashOf(tor);
    QString err;
    {
        Node n(root + QStringLiteral("/p"));
        n.create();
        autoList(n, true, {keep, drop});
        QVERIFY(n.start());
        QCOMPARE(n.be->addTorrent(QString(), tor, root + QStringLiteral("/src"), true, {}, &err), id);
        QTRY_COMPARE_WITH_TIMEOUT(count(n, id, drop), 1, 10000);
        const TorrentTrackers now = ask(n, id);
        QVERIFY(n.be->editTrackers(id, trackerEdit(now, trackersWithout(now.list, {trackerKey(drop)}))));
        QTRY_COMPARE_WITH_TIMEOUT(count(n, id, drop), 0, 10000);
        // the list changes (Apply): the new one comes, the removed one not
        n.settings.setValue(QString(keys::bt::AutoTrackerList), QStringList{keep, drop, later}.join(QLatin1Char('\n')));
        QTRY_COMPARE_WITH_TIMEOUT(count(n, id, later), 1, 10000);
        QCOMPARE(count(n, id, drop), 0);
        QCOMPARE(count(n, id, keep), 1);
        n.plugin->stop();
    }
    Node n(root + QStringLiteral("/p"));
    autoList(n, true, {keep, drop, later});
    n.create();
    QVERIFY(n.start());
    QTest::qWait(1500);
    QCOMPARE(count(n, id, drop), 0);
    QCOMPARE(count(n, id, keep), 1);
    QCOMPARE(count(n, id, later), 1);
    QCOMPARE(count(n, id, own), 1);
}

QTEST_GUILESS_MAIN(TstBtAutoTrackers)
#include "tst_bt_autotrackers.moc"
