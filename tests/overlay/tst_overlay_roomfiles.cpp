// SPDX-License-Identifier: GPL-3.0-or-later
// [chatfiles-618] The Files figure of a chat room member (the room's user list: User, Files, Speed).
// The list on the Chat page reads roomUsers() again only when roomUsersChanged comes (ChatRoomView::
// scheduleUserReload), so every row below looks at the list the way the page does: a View that reloads
// on that signal alone.
//  * receiver: a member's heartbeat with another figure than the one shown changes the list (it used to be
//    taken in silence: a member who joined with 0, a restart while the library was not handed over yet,
//    stayed at 0 until something else changed the list); a rejoin (twice) regains the figure; a peer
//    that keeps its figure keeps what its join said. A hand-driven peer speaks the room messages of
//    every OctoMX version (join, hb, part): it is a 6.17 sender.
//  * sender: a count that changes after the join is told again (room heartbeat, presence) at once,
//    and at most once every filesAnnounceGapMs while it keeps changing; the join of a node whose
//    library has its files but did not hand the list over yet tells the library's count, not 0.
#include "ovl_test_support.h"

#include "ovl_crypto.h"

#include "core/database.h"
#include "core/library.h"
#include "core/net_library.h"
#include "mx/folder_nets.h"
#include "mx/simple_settings.h"

#include <QtCore/QJsonDocument>
#include <QtCore/QTimer>

using namespace mx::ovl;
using namespace ovltest;

namespace {
QString roomTopicFor(const QString &roomId)
{
    return QStringLiteral("mx/room/") +
           QString::fromLatin1(QCryptographicHash::hash(roomId.toUtf8(), QCryptographicHash::Sha1).toHex().left(20));
}

// the room's user list as the Chat page holds it: read again only when roomUsersChanged comes
struct View {
    QList<mx::ChatUser> users;
    int reloads = 0;
    QObject guard;   // a row that fails returns early: the connection goes with the View
    View(mx::ChatBackend *chat, mx::ChatEvents *events, const QString &room)
    {
        users = chat->roomUsers(room);
        QObject::connect(events, &mx::ChatEvents::roomUsersChanged, &guard, [this, chat, room](const QString &id) {
            if (id != room) return;
            users = chat->roomUsers(room);
            ++reloads;
        });
    }
    int filesOf(const QString &userId) const
    {
        for (const mx::ChatUser &u : users)
            if (u.user.id == userId) return u.files;
        return -1;   // not in the list
    }
};

// a room member that speaks the wire by hand (signed envelopes on the room's topic), like every
// OctoMX version since the first: join, hb (every second here: the test timings), part
struct RoomPeer {
    RatsNode node;
    Identity id;
    QString name;
    QString roomId, topic;
    int files = 0;
    QTimer hbTimer;
    bool start(const QString &dir, const QString &nick, const QString &room)
    {
        name = nick;
        roomId = room;
        topic = roomTopicFor(room);
        if (!id.loadOrCreate(dir + QStringLiteral("/id"))) return false;
        RatsNodeConfig c;
        c.protocol = QString::fromLatin1(kOverlayProtocol);
        c.dht = c.mdns = c.reconnect = c.pex = false;
        c.pubsub = true;
        c.json = false;
        c.dataDir = dir;
        if (!node.start(c)) return false;
        node.subscribe(topic);
        hbTimer.setInterval(1000);
        QObject::connect(&hbTimer, &QTimer::timeout, &node, [this] { send("hb"); });
        return true;
    }
    QString userId() const { return id.userId(); }
    qint64 joinTs = 0;   // the signed time of the last join
    void send(const char *t, qint64 ts = 0)
    {
        QJsonObject b;
        b[QStringLiteral("t")] = QString::fromLatin1(t);
        b[QStringLiteral("v")] = 1;
        b[QStringLiteral("id")] = randomId();
        b[QStringLiteral("ts")] = double(ts > 0 ? ts : QDateTime::currentMSecsSinceEpoch());
        b[QStringLiteral("name")] = name;
        b[QStringLiteral("room")] = roomId;
        if (qstrcmp(t, "part") != 0) {
            b[QStringLiteral("files")] = files;
            b[QStringLiteral("conn")] = QStringLiteral("DSL");
            b[QStringLiteral("node")] = node.nodeId();
            b[QStringLiteral("x")] = QString::fromLatin1(id.boxPublicKey().toHex());
        }
        const QByteArray body = QJsonDocument(b).toJson(QJsonDocument::Compact);
        QByteArray e;
        e.append('S');
        e.append(char(1));
        e.append(id.publicKey());
        e.append(id.sign(QByteArray(kOverlayProtocol) + '\n' + topic.toUtf8() + '\n' + body));
        e.append(body);
        node.publish(topic, e);
    }
    // a session of the room: join (the heartbeat follows it at once, as every version does), then a
    // heartbeat every second until leave()
    void join(int count)
    {
        files = count;
        joinTs = QDateTime::currentMSecsSinceEpoch();
        send("join", joinTs);
        send("hb");
        hbTimer.start();
    }
    void leave()
    {
        hbTimer.stop();
        send("part");
    }
};

QList<mx::ChatMessage> linesFrom(const QSignalSpy &spy, const QString &userId)
{
    QList<mx::ChatMessage> out;
    for (const auto &args : spy) {
        const auto m = args.first().value<mx::ChatMessage>();
        if ((m.kind == mx::ChatKind::Join || m.kind == mx::ChatKind::Part) && m.from.id == userId) out << m;
    }
    return out;
}

// the timings of ovl_test_support.h, with the periodic room heartbeat, the periodic presence and the
// member timeout out of the way: a figure that arrives comes from the announce of a change
void quietTimings(Instance &i, int gapMs)
{
    OverlayTimings t;
    t.presenceMs = 600000;
    t.presenceTimeoutMs = 1200000;
    t.heartbeatMs = 600000;
    t.memberTimeoutMs = 1200000;
    t.directoryMs = 1000;
    t.historyDelayMs = 1200;
    t.searchQuietMs = 2500;
    t.searchMaxMs = 8000;
    t.sourcesRepeatMs = 3000;
    t.dialWaitMs = 2500;
    t.filesAnnounceGapMs = gapMs;
    i.plugin->setTimings(t);
}

QList<mx::SharedFile> fakeFiles(int n, const QString &stem)
{
    QList<mx::SharedFile> out;
    for (int k = 0; k < n; ++k) {
        mx::SharedFile f;
        f.name = QStringLiteral("%1 %2.ogg").arg(stem, QString::number(k));
        f.path = QStringLiteral("/srv/share/") + f.name;
        f.size = 1000 + k;
        f.type = mx::mediaTypeForFileName(f.name);
        f.hashes.sha1 = QCryptographicHash::hash(f.path.toUtf8(), QCryptographicHash::Sha1);
        f.hashes.ed2k = QCryptographicHash::hash(f.path.toUtf8(), QCryptographicHash::Md4);
        f.hashed = true;
        out << f;
    }
    return out;
}

int lastPresenceFiles(const QSignalSpy &spy, const QString &userId)
{
    int files = -1;
    for (const auto &args : spy)
        if (args.at(0).value<mx::UserRef>().id == userId && args.at(1).toBool()) files = args.at(2).toInt();
    return files;
}
} // namespace

class TstOverlayRoomFiles : public QObject {
    Q_OBJECT
    const QString room = QStringLiteral("files room");

private slots:
    void initTestCase() { mx::registerMetaTypes(); }

    // receiver: a member who joined with 0 and tells a figure in a later heartbeat is shown with it
    // (the list is told it changed); a figure that stays the same does not reload the list again
    void heartbeatFigureShows()
    {
        Instance A(QStringLiteral("alba"));
        A.start();
        A.chat->joinRoom(room);
        RoomPeer p;
        QVERIFY(p.start(freshDir(QStringLiteral("bruno")), QStringLiteral("bruno"), room));
        p.node.connectTo(A.addr());
        QVERIFY(waitFor([&] { return p.node.peerCount() == 1; }));
        QTest::qWait(1500);   // mesh graft
        View v(A.chat, A.events, room);
        p.join(0);
        QVERIFY(waitFor([&] { return v.filesOf(p.userId()) == 0; }, 5000));
        QTest::qWait(1500);   // heartbeats with the same 0
        p.files = 40000;      // the library was handed over: the next heartbeat says so
        QVERIFY2(waitFor([&] { return v.filesOf(p.userId()) == 40000; }, 4000),
                 qPrintable(QStringLiteral("the list shows %1").arg(v.filesOf(p.userId()))));
        const int reloads = v.reloads;
        QTest::qWait(2500);   // more heartbeats, same figure
        QCOMPARE(v.reloads, reloads);
        QCOMPARE(v.filesOf(p.userId()), 40000);
        p.leave();
        p.node.stop();
    }

    // receiver: the reported sequence. A member restarts twice (left, joined, left, joined), each join
    // with 0 (the library not handed over yet); the figure that follows is shown. Then a member that
    // keeps its figure (every older version) keeps what its join said.
    void rejoinTwiceRegains()
    {
        Instance A(QStringLiteral("alba"));
        A.start();
        A.chat->joinRoom(room);
        RoomPeer p;
        QVERIFY(p.start(freshDir(QStringLiteral("bruno")), QStringLiteral("bruno"), room));
        p.node.connectTo(A.addr());
        QVERIFY(waitFor([&] { return p.node.peerCount() == 1; }));
        QTest::qWait(1500);
        View v(A.chat, A.events, room);
        QSignalSpy lines(A.events, &mx::ChatEvents::messageReceived);
        p.join(40000);
        QVERIFY(waitFor([&] { return v.filesOf(p.userId()) == 40000; }, 5000));
        for (int round = 0; round < 2; ++round) {
            p.leave();
            QVERIFY(waitFor([&] { return v.filesOf(p.userId()) == -1; }, 5000));
            p.join(0);
            QVERIFY(waitFor([&] { return v.filesOf(p.userId()) == 0; }, 5000));
            QTest::qWait(1200);
        }
        p.files = 40000;
        QVERIFY2(waitFor([&] { return v.filesOf(p.userId()) == 40000; }, 4000),
                 qPrintable(QStringLiteral("after two rejoins the list shows %1").arg(v.filesOf(p.userId()))));
        const auto l = linesFrom(lines, p.userId());
        QCOMPARE(l.size(), 5);   // joined, left, joined, left, joined
        for (int k = 0; k < l.size(); ++k) QCOMPARE(int(l.at(k).kind), int(k % 2 == 0 ? mx::ChatKind::Join : mx::ChatKind::Part));
        // a member whose figure stays what its join said
        p.leave();
        QVERIFY(waitFor([&] { return v.filesOf(p.userId()) == -1; }, 5000));
        p.join(385);
        QVERIFY(waitFor([&] { return v.filesOf(p.userId()) == 385; }, 5000));
        QTest::qWait(1500);
        QCOMPARE(v.filesOf(p.userId()), 385);
        // the part of an earlier session, late through the mesh (signed before this session's join): dropped
        const int linesBefore = linesFrom(lines, p.userId()).size();
        p.send("part", p.joinTs - 5000);
        QTest::qWait(1500);
        QCOMPARE(v.filesOf(p.userId()), 385);
        QCOMPARE(linesFrom(lines, p.userId()).size(), linesBefore);
        // a part signed after the join: they leave
        p.hbTimer.stop();
        p.send("part", p.joinTs + 1000);
        QVERIFY(waitFor([&] { return v.filesOf(p.userId()) == -1; }, 5000));
        QCOMPARE(linesFrom(lines, p.userId()).size(), linesBefore + 1);
        QCOMPARE(int(linesFrom(lines, p.userId()).last().kind), int(mx::ChatKind::Part));
        p.node.stop();
    }

    // sender: two real nodes, without periodic heartbeats or presence, and a node that only listens to B's room
    // and presence messages. B's count changes between the heartbeats that follow a join (9 and 16 s after it):
    // A's list shows the new count at once; changes close together are told at most once per gap, the last of
    // them at its end; B's own row follows; A's presence figure (Hotlist, totals) follows too. A count that
    // changes and comes back, or is pushed again unchanged, sends no heartbeat and no presence.
    void changedCountIsTold()
    {
        const int gap = 3000;
        Instance A(QStringLiteral("alba")), B(QStringLiteral("bruno"));
        quietTimings(A, gap);
        quietTimings(B, gap);
        B.library.files = fakeFiles(13, QStringLiteral("song"));
        B.setShared();
        A.start();
        B.start();
        QVERIFY(link(A, B));
        const QString bid = B.me().id;
        const QByteArray bkey = QByteArray::fromHex(bid.toLatin1());
        RatsNode ear;
        RatsNodeConfig c;
        c.dht = c.mdns = c.reconnect = c.pex = false;
        c.pubsub = true;
        c.json = false;
        c.dataDir = freshDir(QStringLiteral("ear"));
        QVERIFY(ear.start(c));
        ear.subscribe(roomTopicFor(room));
        ear.subscribe(QString::fromLatin1(kTopicPresence));
        QElapsedTimer clock;
        clock.start();
        QList<QPair<qint64, QString>> heard;   // B's messages: when, type
        QObject::connect(&ear, &RatsNode::topicMessage, &ear, [&](const QString &, const QString &, const QByteArray &d) {
            if (d.size() <= 98 || d.at(0) != 'S' || d.mid(2, 32) != bkey) return;
            heard.append({clock.elapsed(), QJsonDocument::fromJson(d.mid(98)).object().value(QStringLiteral("t")).toString()});
        });
        auto count = [&](const char *t) {
            int n = 0;
            for (const auto &h : std::as_const(heard)) n += h.second == QLatin1String(t);
            return n;
        };
        ear.connectTo(B.addr());
        QVERIFY(waitFor([&] { return ear.peerCount() == 1; }));
        QTest::qWait(1500);   // mesh graft
        A.chat->joinRoom(room);
        QTest::qWait(500);   // A's join reaches B while B's own join waits for the graft
        B.chat->joinRoom(room);
        View va(A.chat, A.events, room);
        View vb(B.chat, B.events, room);
        QSignalSpy pres(A.events, &mx::ChatEvents::userPresence);
        QVERIFY(waitFor([&] { return count("join") == 1; }, 10000));
        for (const auto &h : std::as_const(heard))   // no heartbeat for the room before B's join
            if (h.second != QLatin1String("presence")) { QCOMPARE(h.second, QStringLiteral("join")); break; }
        qint64 joined = 0;
        for (const auto &h : std::as_const(heard))
            if (h.second == QLatin1String("join")) joined = h.first;
        QVERIFY(waitFor([&] { return va.filesOf(bid) == 13; }, 5000));
        QTest::qWait(qMax<qint64>(0, joined + 10000 - clock.elapsed()));   // past the heartbeat 9 s after the join
        QVERIFY(count("hb") >= 3);   // right after the join, 4 and 9 s later (and one answering A's join)
        const int hbJoin = count("hb");
        QCOMPARE(vb.filesOf(bid), 13);

        const qint64 t0 = clock.elapsed();
        B.library.files = fakeFiles(500, QStringLiteral("song"));
        B.setShared();
        QVERIFY2(waitFor([&] { return va.filesOf(bid) == 500; }, 1500),
                 qPrintable(QStringLiteral("A's list shows %1").arg(va.filesOf(bid))));
        QCOMPARE(count("hb"), hbJoin + 1);   // the heartbeat of the change, not one of the join's (the next is 16 s after it)
        QVERIFY(waitFor([&] { return vb.filesOf(bid) == 500; }, 500));   // B's own row
        QVERIFY(waitFor([&] { return lastPresenceFiles(pres, bid) == 500; }, 1500));
        // two more changes at once: not told before the gap is over, then the last one
        B.library.files = fakeFiles(600, QStringLiteral("song"));
        B.setShared();
        B.library.files = fakeFiles(700, QStringLiteral("song"));
        B.setShared();
        QTest::qWait(qMax<qint64>(0, t0 + gap - 800 - clock.elapsed()));
        QCOMPARE(va.filesOf(bid), 500);
        QVERIFY2(waitFor([&] { return va.filesOf(bid) == 700; }, 2500),
                 qPrintable(QStringLiteral("A's list shows %1 after the gap").arg(va.filesOf(bid))));
        QVERIFY(waitFor([&] { return lastPresenceFiles(pres, bid) == 700; }, 1500));
        QCOMPARE(vb.filesOf(bid), 700);
        QCOMPARE(count("hb"), hbJoin + 2);
        QVERIFY2(clock.elapsed() < joined + 15500, "the row ran into the heartbeat 16 s after the join");

        // past that heartbeat: a count that changes and comes back at once, the same count again, other files of the
        // same number: nothing is sent for a whole gap and more
        QTest::qWait(qMax<qint64>(0, joined + 16800 - clock.elapsed()));
        QCOMPARE(count("hb"), hbJoin + 3);   // the join's last one
        const int hbs = count("hb"), presences = count("presence");
        B.library.files = fakeFiles(800, QStringLiteral("song"));
        B.setShared();
        B.library.files = fakeFiles(700, QStringLiteral("song"));
        B.setShared();
        B.setShared();
        B.library.files = fakeFiles(700, QStringLiteral("tune"));
        B.setShared();
        QTest::qWait(gap + 1000);
        QCOMPARE(count("hb"), hbs);
        QCOMPARE(count("presence"), presences);
        QCOMPARE(va.filesOf(bid), 700);
        ear.stop();
    }

    // sender: the program hands the shared list to the networks a moment after it starts them (the
    // library's first push); a node that joins a room before that tells the files its library has,
    // the count a browse of it would list, not 0
    void joinBeforeTheListTellsTheLibrary()
    {
        Instance A(QStringLiteral("alba")), B(QStringLiteral("bruno"));
        quietTimings(A, 3000);
        quietTimings(B, 3000);
        B.library.files = fakeFiles(250, QStringLiteral("clip"));   // after init: the list was not handed over
        const int listingsAtStart = B.library.listings;
        A.start();
        B.start();
        QVERIFY(link(A, B));
        A.chat->joinRoom(room);
        QTest::qWait(300);
        View va(A.chat, A.events, room);
        QSignalSpy lines(A.events, &mx::ChatEvents::messageReceived);
        B.chat->joinRoom(room);
        const QString bid = B.me().id;
        QVERIFY2(waitFor([&] { return va.filesOf(bid) >= 0; }, 8000), "B not in A's list");
        QCOMPARE(va.filesOf(bid), 250);
        // its join line (the join and the heartbeat after it can come in either order) and then quiet
        QVERIFY(waitFor([&] { return linesFrom(lines, bid).size() == 1; }, 5000));
        QTest::qWait(500);
        QCOMPARE(va.filesOf(bid), 250);
        View vb(B.chat, B.events, room);
        QCOMPARE(vb.filesOf(bid), 250);   // B's own row
        // the library was asked once for its count, not at every status update, hello, heartbeat and list re-read
        QCOMPARE(B.library.listings - listingsAtStart, 1);
        // the list comes: the same count, nothing more to tell
        const int reloads = va.reloads;
        B.setShared();
        QTest::qWait(1000);
        QCOMPARE(va.filesOf(bid), 250);
        QCOMPARE(va.reloads, reloads);
    }

    // [rev-chatfiles] before the first push the count (room join, own row) and a browse of us come from the
    // library view the core gives the OctoMX network (NetLibrary, NetworkManager::viewFor): a folder switched off
    // for this network and a file the user unshared (a grey row) are left out of both, as the pushed list does
    void beforeTheListLeavesOutWhatIsNotShared()
    {
        const QString root = freshDir(QStringLiteral("lib")) + QStringLiteral("/share");
        auto put = [](const QString &path, int n) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile f(path);
            if (!f.open(QIODevice::WriteOnly)) return false;
            return f.write(QByteArray(n, char('a' + n % 7))) == n;
        };
        QVERIFY(put(root + QStringLiteral("/near/heron-song.bin"), 120001));
        QVERIFY(put(root + QStringLiteral("/near/wren-notes.bin"), 90002));
        QVERIFY(put(root + QStringLiteral("/far/otter-notes.bin"), 70003));
        mx::Database db;
        QVERIFY(db.open(QFileInfo(root).absolutePath() + QStringLiteral("/octomx.db")));
        mx::SimpleSettings ls;
        ls.setValue(mx::keys::library::WatchFolders, false);
        mx::Library lib(&ls, &db);
        lib.addFolder(root, true);
        lib.start();
        QVERIFY(lib.waitIdle(60000));
        QCOMPARE(lib.fileCount(), 3);
        lib.setFolderNet({root + QStringLiteral("/far")}, mx::Net::Overlay, false);
        lib.unshareFile(root + QStringLiteral("/near/wren-notes.bin"));
        QVERIFY(lib.waitIdle(60000));
        mx::NetLibrary view(&lib, mx::Net::Overlay);
        QCOMPARE(view.sharedFiles().size(), 1);

        Instance A(QStringLiteral("alba"));
        Instance B(QStringLiteral("bruno"), QString(), 0, [&view](mx::PluginContext &c, mx::SimpleSettings &) { c.library = &view; });
        quietTimings(A, 3000);
        quietTimings(B, 3000);
        A.start();
        B.start();   // B is never handed a list: the moment before the library's first push
        QVERIFY(link(A, B));
        QSignalSpy res(A.plugin, &mx::NetworkPlugin::browseResults);
        A.plugin->browse(31, B.me());
        QVERIFY(waitFor([&] { return !res.isEmpty() && res.last().at(3).toBool(); }, 15000));
        QStringList names;
        for (const auto &args : res)
            for (const mx::BrowseEntry &e : args.at(2).value<QList<mx::BrowseEntry>>()) names << QFileInfo(QString(e.path).replace(QLatin1Char('\\'), QLatin1Char('/'))).fileName();
        QCOMPARE(names, QStringList{QStringLiteral("heron-song.bin")});
        A.chat->joinRoom(room);
        QTest::qWait(300);
        View va(A.chat, A.events, room);
        B.chat->joinRoom(room);
        const QString bid = B.me().id;
        QVERIFY(waitFor([&] { return va.filesOf(bid) >= 0; }, 8000));
        QCOMPARE(va.filesOf(bid), 1);
        lib.stop();
    }

    void cleanupTestCase() { QVERIFY(RatsNode::waitAllStopped(8000)); }
};

QTEST_GUILESS_MAIN(TstOverlayRoomFiles)
#include "tst_overlay_roomfiles.moc"
