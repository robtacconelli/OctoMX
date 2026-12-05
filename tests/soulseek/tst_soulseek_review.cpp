// SPDX-License-Identifier: GPL-3.0-or-later
// Soulseek: hostile users, hosts and parents. One test per finding of docs/briefs/slsk-1-review.md
// (the number is in the name). A stranger is a host with another address (127.0.0.2) that claims the
// name of a real user.
#include "soulseek_node.h"
#include "slsk_source.h"
#include "slsk_upload.h"

#include <QtTest/QSignalSpy>

using namespace slsktest;
namespace k = mx::keys;

namespace {
const QString kName = QStringLiteral("Big Buck Bunny 720p.mkv");

mx::SearchSource source(const QString &user, const QString &path)
{
    mx::SearchSource s;
    s.net = s.user.net = mx::Net::Soulseek;
    s.user.id = s.user.name = user;
    s.extra.insert(QStringLiteral("path"), path);
    return s;
}

// Somebody with another address
struct Stranger {
    QTcpSocket s;
    FrameReader in;
    QList<QPair<quint32, QByteArray>> got;      // 'P' messages
    bool ok = false;
    explicit Stranger(quint16 port, const char *from = "127.0.0.2")
    {
        if (!s.bind(QHostAddress(QString::fromLatin1(from)), 0)) return;   // macOS has 127.0.0.1 only
        s.connectToHost(QHostAddress::LocalHost, port);
        ok = s.waitForConnected(3000);
        QObject::connect(&s, &QTcpSocket::readyRead, &s, [this] { read(); });
    }
    void read()
    {
        in.feed(s.readAll());
        QByteArray m;
        while (in.next(4, [](quint32) { return qint64(64) << 20; }, &m) == FrameReader::Frame) {
            Reader r(m);
            const quint32 code = r.u32();
            got << qMakePair(code, m.mid(4));
        }
    }
    void hello(const QString &name, char type = 'P') { s.write(frame8(1, Writer().str(name).str(QByteArray(1, type)).u32(0).d)); }
    void pierce(quint32 token) { s.write(frame8(0, Writer().u32(token).d)); }
    void send(quint32 code, const QByteArray &d) { s.write(frame32(code, d)); }
    int count(quint32 code) const { int n = 0; for (const auto &m : got) if (m.first == code) ++n; return n; }
    bool closed() const { return s.state() == QAbstractSocket::UnconnectedState; }
};
#define STRANGER_OR_SKIP(x) if (!(x).ok) QSKIP("this system has no second loopback address")

// A test of many users has each of them at an address of his own, n of them from `first` on: Linux has all of 127/8,
// macOS only the addresses added to lo0 (the macOS workflows add them). A socket that cannot be bound to its address
// would connect from 127.0.0.1, and all of them would be one host.
bool haveAddresses(quint32 first, int n)
{
    for (int i = 0; i < n; ++i) {
        QTcpSocket s;
        if (!s.bind(QHostAddress(first + quint32(i)), 0)) return false;
    }
    return true;
}
#define ADDRESSES_OR_SKIP(first, n)                                                                                           \
    if (!haveAddresses(first, n))                                                                                              \
    QSKIP(qPrintable(QStringLiteral("needs the loopback addresses %1 to %2 (macOS: sudo ifconfig lo0 alias 127.x.y.z up)")      \
                         .arg(ipText(first), ipText(first + quint32(n) - 1))))

// The longest time the event loop was held up
struct Stall {
    QTimer t;
    QElapsedTimer c;
    qint64 worst = 0;
    Stall()
    {
        c.start();
        QObject::connect(&t, &QTimer::timeout, [this] { worst = qMax(worst, c.restart()); });
        t.start(2);
    }
    qint64 take() { const qint64 w = qMax(worst, c.restart()); worst = 0; return w; }   // also a block that still lasts
};

// An upload limit: so many bytes per second; counts how often it is asked
class SlowLimiter : public gnuttest::CountingLimiter {
public:
    int bps = 20000, asked = 0;
    qint64 acquireFor(Dir, mx::Net, qint64 bytes) override
    {
        ++asked;
        if (!c.isValid()) c.start();
        tokens = qMin<double>(bps / 10.0, tokens + double(c.restart()) * bps / 1000.0);
        const qint64 n = qMin<qint64>(bytes, qint64(tokens));
        tokens -= double(n);
        return n;
    }
private:
    QElapsedTimer c;
    double tokens = 0;
};

QByteArray answer(const QString &who, quint32 token)
{
    return deflateZ(Writer().str(who).u32(token).u32(1).u8(1).str(QStringLiteral("x\\ubuntu desktop.iso")).u64(1000).str(QByteArray()).u32(0)
                        .u8(1).u32(1).u32(0).d);
}

QList<mx::SharedFile> manyFiles(int n, int perFolder = 1000000)
{
    QList<mx::SharedFile> l;
    for (int i = 0; i < n; ++i) {
        mx::SharedFile f;
        f.name = QStringLiteral("common track %1 of the collection.txt").arg(i);
        f.path = QStringLiteral("/share/Folder %1/%2").arg(i / perFolder).arg(f.name);
        f.size = 1000 + i;
        f.hashes.sha1 = QByteArray::number(i).rightJustified(20, '0');
        f.hashed = true;
        l << f;
    }
    return l;
}
}

class TestSoulseekReview : public QObject {
    Q_OBJECT
private slots:
    void f01_nobodyFeedsAFileUnderAnotherName()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        srv.unreachable << QStringLiteral("bob");
        srv.dropConnect = true;
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        QVERIFY(a.up() && b.up());
        const QString path = QStringLiteral("OctoMX\\Films\\") + kName;
        mx::RangeSource *src = a.plugin.openSource(QStringLiteral("d"), {}, 300000, source(QStringLiteral("bob"), path));
        bool fed = false;
        connect(src, &mx::RangeSource::stateChanged, this, [&] { if (src->state() == mx::RangeSource::Ready) fed = true; });
        src->open();
        QTest::qWait(800);   // the direct way to bob has failed by now
        Stranger s(a.plugin.port());
        STRANGER_OR_SKIP(s);
        s.hello(QStringLiteral("bob"));
        for (int i = 0; i < 20 && !fed; ++i) {
            s.send(peer::TransferRequest, Writer().u32(1).u32(777).str(path).u64(300000).d);
            QTest::qWait(100);
            for (const auto &m : std::as_const(s.got)) {
                Reader r(m.second);
                if (m.first != peer::TransferResponse || r.u32() != 777 || r.u8() == 0) continue;
                Stranger f(a.plugin.port());
                f.hello(QStringLiteral("bob"), 'F');
                f.s.write(Writer().u32(777).d);
                QTest::qWait(300);
                break;
            }
        }
        QVERIFY2(!fed, "a stranger's file connection was taken for bob's");
        QVERIFY(src->state() != mx::RangeSource::Ready);
        delete src;
    }

    void f02_tokensCannotBeGuessed()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        srv.unreachable << QStringLiteral("carol");
        srv.accounts.insert(QStringLiteral("carol"), "x");
        Node a(QStringLiteral("alice"), srv), c(QStringLiteral("carol"), srv, QStringLiteral("x"));
        QVERIFY(a.up() && c.up());
        srv.users[QStringLiteral("carol")].sock->blockSignals(true);   // she never answers
        mx::SearchQuery q;
        q.id = 1;
        q.text = QStringLiteral("ubuntu iso");
        a.plugin.search(q);
        srv.dropConnect = true;
        mx::RangeSource *src = a.plugin.openSource(QStringLiteral("d"), {}, 1000, source(QStringLiteral("carol"), QStringLiteral("x\\y")));
        src->open();
        QTest::qWait(300);
        std::vector<std::unique_ptr<Stranger>> all;
        for (quint32 t = 1; t <= 12; ++t) {
            all.push_back(std::make_unique<Stranger>(a.plugin.port()));
            STRANGER_OR_SKIP(*all.back());
            all.back()->pierce(t);
        }
        QTest::qWait(1000);
        int asked = 0;
        for (const auto &s : all) asked += s->count(peer::QueueUpload);
        QCOMPARE(asked, 0);
        delete src;
    }

    void f03_aSlowUploadKeepsOneTimer()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        SlowLimiter slow;
        b.plugin.init(gnuttest::makeContext(&b.settings, &b.library, &slow, b.dir));
        const QByteArray data = gnuttest::makeTestData(3000000, 3);
        b.addFile(QStringLiteral("Films/") + kName, data);
        b.share();
        QVERIFY(a.up() && b.up());
        gnuttest::MemDownloader d(data.size());
        mx::RangeSource *src = a.plugin.openSource(QStringLiteral("d"), {}, data.size(), source(QStringLiteral("bob"), QStringLiteral("OctoMX\\Films\\") + kName));
        d.addSource(src);
        QVERIFY(QTest::qWaitFor([&] { return slow.asked > 0; }, 10000));
        QTest::qWait(15000);
        const int before = slow.asked;
        QTest::qWait(2000);
        QVERIFY2(slow.asked > before, "the upload stands still");
        QVERIFY2(slow.asked - before < 300, qPrintable(QStringLiteral("asked the limiter %1 times in 2 s").arg(slow.asked - before)));
        delete src;
    }

    void f04_aSmallListNeverFillsTheMemory()
    {
        Writer w;
        w.u32(1).str(QByteArray(4000, 'a')).u32(40000);
        for (int i = 0; i < 40000; ++i) w.u8(1).str(QByteArray("b")).u64(1).str(QByteArray()).u32(0);
        const QByteArray z = deflateZ(w.d);
        QList<File> l;
        parseShares(z, &l);
        qint64 chars = 0;
        for (const File &f : std::as_const(l)) chars += f.path.size();
        QVERIFY2(chars < qint64(70) << 20, qPrintable(QStringLiteral("%1 bytes became %2 characters").arg(z.size()).arg(chars)));
    }

    void f05_hotlistOnlyMeansTheRealUser()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        b.settings.setValue(k::messages::AllowBrowse, QStringLiteral("hotlist"));
        b.addFile(QStringLiteral("private/diary.txt"), "dear diary");
        b.share();
        mx::UserRef u;
        u.net = mx::Net::Soulseek;
        u.id = u.name = QStringLiteral("alice");
        b.plugin.setHotlist({u});
        QVERIFY(a.up() && b.up());
        QTest::qWait(500);
        Stranger s(b.plugin.port());
        STRANGER_OR_SKIP(s);
        s.hello(QStringLiteral("alice"));
        s.send(peer::SharesRequest, QByteArray());
        s.send(peer::FolderRequest, Writer().u32(1).str(QStringLiteral("OctoMX\\private")).d);
        QTest::qWait(1500);
        for (const auto &m : std::as_const(s.got)) {
            QByteArray raw;
            inflateZ(m.second, 1 << 20, &raw);
            QVERIFY2(!raw.contains("diary"), "the list went to somebody who only said he is alice");
        }
        // the real one gets it
        QList<mx::BrowseEntry> got;
        bool end = false;
        QObject here;
        connect(&a.plugin, &mx::NetworkPlugin::browseResults, &here, [&](quint32, const mx::UserRef &, const QList<mx::BrowseEntry> &l, bool fin) { got << l; end = fin; });
        u.id = u.name = QStringLiteral("bob");
        a.plugin.browse(1, u);
        QVERIFY(QTest::qWaitFor([&] { return end; }, 8000));
        QCOMPARE(got.size(), 1);
    }

    void f07_searchWithManyExclusions()
    {
        ShareIndex x;
        x.set(manyFiles(100000));
        QString terms = QStringLiteral("common track");
        for (int i = 0; i < 200; ++i) terms += QStringLiteral(" -q%1").arg(i % 10);
        QElapsedTimer t;
        t.start();
        x.search(terms + QStringLiteral(" -txt"), 150, {});   // the last one leaves nothing
        QVERIFY2(t.elapsed() < 150, qPrintable(QStringLiteral("%1 ms").arg(t.elapsed())));
    }

    void f07_messagesDoNotHoldUpTheProgram_data()
    {
        QTest::addColumn<bool>("real");
        QTest::newRow("a stranger") << false;
        QTest::newRow("a real user") << true;
    }
    void f07_messagesDoNotHoldUpTheProgram()
    {
        QFETCH(bool, real);
        FakeServer srv;
        QVERIFY(srv.start());
        Node b(QStringLiteral("bob"), srv);
        b.plugin.setSharedFiles(manyFiles(100000));
        QVERIFY(b.up());
        mx::SearchQuery q;
        q.id = 1;
        q.text = QStringLiteral("ubuntu iso");
        b.plugin.search(q);
        QTest::qWait(4000);
        // answers nobody asked for, small on the wire
        Writer w;
        w.str(QStringLiteral("eve")).u32(0x7ffffff0).u32(300000);
        for (int i = 0; i < 300000; ++i) w.u8(1).str(QByteArray("ab")).u64(1).str(QByteArray()).u32(0);
        w.u8(1).u32(1).u32(0);
        const QByteArray z = deflateZ(w.d);
        if (real) srv.users.insert(QStringLiteral("eve"), FakeServer::User());   // logged in, at 127.0.0.1
        Stranger s(b.plugin.port(), real ? "127.0.0.1" : "127.0.0.2");
        STRANGER_OR_SKIP(s);
        s.hello(QStringLiteral("eve"));
        Stall st;
        QByteArray many;
        for (int i = 0; i < 12; ++i) many += frame32(peer::SearchResponse, z);
        s.s.write(many);
        QTest::qWait(1500);
        const qint64 one = st.take();
        many.clear();
        for (int i = 0; i < 40; ++i) many += frame32(peer::FolderRequest, Writer().u32(1).str(QStringLiteral("OctoMX\\Folder 0")).d);
        for (int i = 0; i < 10; ++i) many += frame32(peer::SharesRequest);
        s.s.write(many);
        QTest::qWait(1500);
        const qint64 two = st.take();
        qInfo() << "held up by search answers:" << one << "ms, by folder and list requests:" << two << "ms";
        QVERIFY2(one < 350 && two < 350, qPrintable(QStringLiteral("%1 and %2 ms").arg(one).arg(two)));
        // the real one is served all the same, the other one gets nothing
        if (real) QVERIFY(QTest::qWaitFor([&] { return s.count(peer::FolderResponse) + s.count(peer::SharesResponse) > 0; }, 15000));
        else QCOMPARE(s.got.size(), 0);
    }

    void f07_noWorkWithoutAnAccount()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node b(QStringLiteral("bob"), srv);
        const QList<mx::SharedFile> l = manyFiles(200000);
        QElapsedTimer t;
        t.start();
        b.plugin.setSharedFiles(l);
        QVERIFY2(t.elapsed() < 100, qPrintable(QStringLiteral("%1 ms").arg(t.elapsed())));
    }

    void f08_nobodySpeaksForAnother()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        b.settings.setValue(k::transfers::MaxUploads, 0);
        b.addFile(QStringLiteral("x/one.iso"), gnuttest::makeTestData(1000, 9));
        b.share();
        QVERIFY(a.up() && b.up());
        const QString path = QStringLiteral("OctoMX\\x\\one.iso");
        mx::RangeSource *src = a.plugin.openSource(QStringLiteral("d"), {}, 1000, source(QStringLiteral("bob"), path));
        src->open();
        QTRY_COMPARE_WITH_TIMEOUT(src->state(), mx::RangeSource::Queued, 8000);
        Stranger s(a.plugin.port());
        STRANGER_OR_SKIP(s);
        s.hello(QStringLiteral("bob"));
        s.send(peer::UploadDenied, Writer().str(path).str(QStringLiteral("File not shared.")).d);
        s.send(peer::PlaceInQueueResponse, Writer().str(path).u32(4444).d);
        QTest::qWait(1000);
        QCOMPARE(src->state(), mx::RangeSource::Queued);
        QVERIFY(!src->stateText().contains(QLatin1String("4444")));
        QVERIFY2(!a.plugin.existingPeer(QStringLiteral("bob")) || a.plugin.existingPeer(QStringLiteral("bob"))->peerIp() == 0x7f000001,
                 "the stranger's connection took the place of bob's");
        delete src;
    }

    // strangers who claim one name after the other use up what we ask the server; the user we wait for is
    // known all the same
    void f08_strangersDoNotKeepTheRealOneOut()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        b.settings.setValue(k::transfers::MaxUploads, 0);
        b.addFile(QStringLiteral("x/one.iso"), gnuttest::makeTestData(1000, 9));
        b.share();
        a.plugin.timing.addressMs = 0;   // what the server said is old: it has to be asked who this is
        a.plugin.checkPace.burst = 1;
        a.plugin.checkPace.everyMs = 3600000;
        QVERIFY(a.up() && b.up());
        QTRY_VERIFY(srv.users[QStringLiteral("bob")].port != 0);
        std::unique_ptr<mx::RangeSource> src(a.plugin.openSource(QStringLiteral("d"), {}, 1000, source(QStringLiteral("bob"), QStringLiteral("OctoMX\\x\\one.iso"))));
        src->open();
        QTRY_COMPARE_WITH_TIMEOUT(src->state(), mx::RangeSource::Queued, 8000);
        // one question per hour, and a stranger has it
        Stranger s(a.plugin.port());
        STRANGER_OR_SKIP(s);
        s.hello(QStringLiteral("eve"));
        s.send(peer::UserInfoRequest, QByteArray());
        QVERIFY(QTest::qWaitFor([&] { return s.closed(); }, 5000));
        int refused = 0;
        QObject here;
        connect(&b.plugin, &mx::NetworkPlugin::uploadChanged, &here, [&](const mx::TransferInfo &t) { if (t.state == mx::TransferState::Error) ++refused; });
        b.settings.setValue(k::transfers::MaxUploads, 4);   // bob's turn to send
        gnuttest::MemDownloader d(1000);
        d.addSource(src.get());
        QVERIFY(QTest::qWaitFor([&] { return d.done(); }, 10000));
        QCOMPARE(refused, 0);   // at once, not after a few refusals
    }

    void f09_oneUserCannotBlockTheOthers()
    {
#ifndef Q_OS_LINUX
        QSKIP("needs a port that does not answer");
#else
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.up());
        QTcpServer full;   // its queue is full: further connections hang
        full.setListenBacklogSize(1);
        QVERIFY(full.listen(QHostAddress::LocalHost, 0));
        full.pauseAccepting();
        std::vector<std::unique_ptr<QTcpSocket>> fill;
        for (int i = 0; i < 4; ++i) {
            fill.push_back(std::make_unique<QTcpSocket>());
            fill.back()->connectToHost(QHostAddress::LocalHost, full.serverPort());
        }
        QTest::qWait(300);
        auto ask = [&](const QString &who, char type, quint16 port, quint32 token, quint32 ip = 0x7f000001) {
            srv.send(QStringLiteral("alice"), srv::ConnectToPeer, Writer().str(who).str(QByteArray(1, type)).u32(ip).u32(port).u32(token).u8(0).u32(0).u32(0).d);
        };
        for (quint32 i = 0; i < 1000; ++i) ask(QStringLiteral("eve"), i % 2 ? 'F' : 'P', full.serverPort(), i + 1);
        QTest::qWait(500);
        QTcpServer good;
        QVERIFY(good.listen(QHostAddress::AnyIPv4, 0));
        ask(QStringLiteral("bob"), 'P', good.serverPort(), 5000, 0x7f000003);   // everybody has an address of his own
        QVERIFY(QTest::qWaitFor([&] { return good.hasPendingConnections(); }, 4000));
#endif
    }

    void f10_oneHostCannotTakeEveryConnection()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        QVERIFY(a.up() && b.up());
        std::vector<std::unique_ptr<Stranger>> all;
        for (int i = 0; i < 320; ++i) {
            all.push_back(std::make_unique<Stranger>(a.plugin.port()));
            STRANGER_OR_SKIP(*all.back());
            all.back()->hello(QStringLiteral("eve%1").arg(i));
            if (i % 20 == 0) QTest::qWait(1);
        }
        QTest::qWait(500);
        QVERIFY2(a.plugin.linkCount() < 20, qPrintable(QStringLiteral("%1 connections").arg(a.plugin.linkCount())));
    }

    void f11_inventedNamesDoNotFillTheQueue()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node b(QStringLiteral("bob"), srv);
        b.settings.setValue(k::transfers::MaxUploads, 0);
        for (int i = 0; i < 100; ++i) b.addFile(QStringLiteral("x/f%1.txt").arg(i), QByteArray(i + 1, 'x'));
        b.share();
        QVERIFY(b.up());
        QTest::qWait(500);
        std::vector<std::unique_ptr<Stranger>> all;
        for (int n = 0; n < 5; ++n) {
            all.push_back(std::make_unique<Stranger>(b.plugin.port()));
            STRANGER_OR_SKIP(*all.back());
            all.back()->hello(QStringLiteral("eve%1").arg(n));
            for (int i = 0; i < 100; ++i) all.back()->send(peer::QueueUpload, Writer().str(QStringLiteral("OctoMX\\x\\f%1.txt").arg(i)).d);
        }
        QTest::qWait(1500);
        QCOMPARE(b.plugin.uploads()->queued(), 0);
    }

    // a real user this time: his own limit, the messages that wait for the proof, answers nobody reads
    void f11_aRealUserHasLimitsToo()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node b(QStringLiteral("bob"), srv);
        b.settings.setValue(k::transfers::MaxUploads, 0);
        QList<mx::SharedFile> l = manyFiles(400);
        b.plugin.setSharedFiles(l);
        QVERIFY(b.up());
        srv.users.insert(QStringLiteral("eve"), FakeServer::User());
        Stranger s(b.plugin.port(), "127.0.0.1");
        s.hello(QStringLiteral("eve"));
        for (int i = 0; i < 400; ++i)
            s.send(peer::QueueUpload, Writer().str(QStringLiteral("OctoMX\\Folder 0\\") + l.at(i).name).d);
        QVERIFY(QTest::qWaitFor([&] { return s.count(peer::UploadDenied) > 0; }, 8000));   // "Too many files"
        QVERIFY(b.plugin.uploads()->queued() <= 100);
        // asks on and on and does not read
        QObject::disconnect(&s.s, &QTcpSocket::readyRead, nullptr, nullptr);
        s.s.setReadBufferSize(1000);
        QByteArray many;
        for (int i = 0; i < 5000; ++i) many += frame32(peer::UserInfoRequest);
        for (int i = 0; i < 60; ++i) { s.s.write(many); QTest::qWait(20); }
        QTest::qWait(500);
        PeerLink *link = b.plugin.existingPeer(QStringLiteral("eve"));
        QVERIFY(!link || link->pendingBytes() < (2 << 20));
    }

    void f12_onlyAConfirmedAccountLogsInByItself()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.up());
        a.settings.setValue(k::soulseek::UserName, QStringLiteral("ali"));   // typing a new name
        QTest::qWait(200);
        a.plugin.stop();    // the network adapter changed: NetworkManager restarts every network
        a.plugin.start();
        QTest::qWait(800);
        QVERIFY2(!srv.accounts.contains(QStringLiteral("ali")), "an account was made of a half typed name");
        QCOMPARE(srv.logins.size(), 1);
    }

    void f14_sharePathsAreStable()
    {
        QList<mx::SharedFile> l = manyFiles(4, 2);
        l[0].path = QStringLiteral("/a/Live/one.mp3"); l[0].name = QStringLiteral("one.mp3");
        l[1].path = QStringLiteral("/b/Live/one.mp3"); l[1].name = QStringLiteral("one.mp3");
        ShareIndex x, y;
        x.set({l[0], l[1]});
        y.set({l[1], l[0]});
        auto where = [](const ShareIndex &i) {
            QMap<QString, QString> m;
            for (const ShareIndex::Entry *e : i.search(QStringLiteral("one mp3"), 10, {})) m.insert(e->file.path, e->path);
            return m;
        };
        QCOMPARE(where(x).size(), 2);
        QCOMPARE(where(x), where(y));
    }

    void f15_oneUserDoesNotFillTheList()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.up());
        QList<mx::SearchHit> hits;
        QObject here;
        connect(&a.plugin, &mx::NetworkPlugin::searchHits, &here, [&](quint32, const QList<mx::SearchHit> &h) { hits << h; });
        mx::SearchQuery q;
        q.id = 1;
        q.text = QStringLiteral("ubuntu iso");
        a.plugin.search(q);
        QTRY_COMPARE(srv.searches.size(), 1);
        // one host under ten names
        std::vector<std::unique_ptr<Stranger>> all;
        for (int n = 0; n < 10; ++n) {
            Writer w;
            const QString me = QStringLiteral("spam%1").arg(n);
            w.str(me).u32(srv.lastToken).u32(1000);
            for (int i = 0; i < 1000; ++i) w.u8(1).str(QStringLiteral("x\\ubuntu %1 %2.iso").arg(n).arg(i)).u64(quint64(1000 + i)).str(QByteArray()).u32(0);
            w.u8(1).u32(1).u32(0);
            all.push_back(std::make_unique<Stranger>(a.plugin.port()));
            STRANGER_OR_SKIP(*all.back());
            all.back()->hello(me);
            all.back()->send(peer::SearchResponse, deflateZ(w.d));
            QTest::qWait(60);
        }
        QTest::qWait(700);
        QVERIFY(!hits.isEmpty());
        QHash<QString, int> per;
        for (const mx::SearchHit &h : std::as_const(hits)) ++per[h.sources.first().user.id];
        for (int n : std::as_const(per)) QVERIFY2(n <= 200, qPrintable(QStringLiteral("%1 hits of one user").arg(n)));
        QVERIFY2(hits.size() <= 400, qPrintable(QStringLiteral("%1 hits of one host").arg(hits.size())));
    }

    void f16_noNameAndNoPasswordInTheLog()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alicezz"), srv, QStringLiteral("pass-zitrone"));
        QStringList said;
        QObject here;   // gone before what its slots write to
        connect(&a.plugin, &mx::NetworkPlugin::logMessage, &here, [&](const QString &t) { said << t; });
        connect(&a.plugin, &mx::NetworkPlugin::statusChanged, &here, [&](const mx::NetworkStatus &s) { said << s.statusText; });
        srv.refuse = "your password is pass-zitrone";
        a.plugin.start();
        QVERIFY(QTest::qWaitFor([&] { return a.plugin.status().state == mx::ConnState::Error; }, 5000));
        srv.refuse.clear();
        a.plugin.stop();
        QVERIFY(a.up());
        for (const mx::PortBinding &b : a.plugin.diagnostics().bindings) said << b.purpose << b.error;
        for (const QString &t : std::as_const(said))
            QVERIFY2(!t.contains(QLatin1String("pass-zitrone")) && !t.contains(QLatin1String("alicezz")), qPrintable(t));
    }

    void f17_silentParentsAreLeft()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node b(QStringLiteral("bob"), srv);
        b.plugin.timing.candidateMs = 2000;   // a minute
        b.plugin.timing.parentMs = 3000;      // five minutes
        b.addFile(QStringLiteral("iso/ubuntu desktop.iso"), gnuttest::makeTestData(5000, 1));
        b.share();
        QVERIFY(b.up());
        QTRY_COMPARE(srv.users[QStringLiteral("bob")].noParent, 1);
        QTcpServer parent;
        QVERIFY(parent.listen(QHostAddress::LocalHost, 0));
        auto name = [&](const QString &who) {
            srv.send(QStringLiteral("bob"), srv::PossibleParents, Writer().u32(1).str(who).u32(0x7f000001).u32(parent.serverPort()).d);
            return QTest::qWaitFor([&] { return parent.hasPendingConnections(); }, 5000) ? parent.nextPendingConnection() : nullptr;
        };
        // one that never says anything
        QTcpSocket *s = name(QStringLiteral("carol"));
        QVERIFY(s);
        QCOMPARE(b.plugin.linkCount(), 1);
        QVERIFY2(QTest::qWaitFor([&] { return b.plugin.linkCount() == 0; }, 8000), "a silent candidate is kept");
        delete s;
        // one that became our parent and then died without closing the connection
        s = name(QStringLiteral("dave"));
        QVERIFY(s);
        s->write(frame8(dist::BranchLevel, Writer().u32(0).d));
        s->write(frame8(dist::Search, Writer().u32(49).str(QStringLiteral("nobody")).u32(1).str(QStringLiteral("nothing like it")).d));
        QTRY_COMPARE(srv.users[QStringLiteral("bob")].noParent, 0);
        QVERIFY2(QTest::qWaitFor([&] { return srv.users[QStringLiteral("bob")].noParent == 1; }, 8000), "a dead parent is kept");
        delete s;
    }

    void f18_aParentCannotMakeUsFloodTheServer()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node b(QStringLiteral("bob"), srv);
        b.addFile(QStringLiteral("iso/ubuntu desktop.iso"), gnuttest::makeTestData(5000, 1));
        b.share();
        QVERIFY(b.up());
        QTRY_COMPARE(srv.users[QStringLiteral("bob")].noParent, 1);
        QTcpServer parent;
        QVERIFY(parent.listen(QHostAddress::LocalHost, 0));
        srv.send(QStringLiteral("bob"), srv::PossibleParents, Writer().u32(1).str(QStringLiteral("carol")).u32(0x7f000001).u32(parent.serverPort()).d);
        QVERIFY(QTest::qWaitFor([&] { return parent.hasPendingConnections(); }, 5000));
        QTcpSocket *s = parent.nextPendingConnection();
        s->write(frame8(dist::BranchLevel, Writer().u32(0).d));
        s->write(frame8(dist::Search, Writer().u32(49).str(QStringLiteral("nobody")).u32(1).str(QStringLiteral("nothing like it")).d));
        QTRY_COMPARE(srv.users[QStringLiteral("bob")].noParent, 0);
        const qsizetype before = srv.seen.size();
        for (quint32 i = 0; i < 500; ++i) {
            s->write(frame8(dist::BranchLevel, Writer().u32(i % 2 + 1).d));
            s->write(frame8(dist::BranchRoot, Writer().str(QStringLiteral("root%1").arg(i % 2)).d));
            s->write(frame8(dist::Search, Writer().u32(49).str(QStringLiteral("eve%1").arg(i)).u32(i).str(QStringLiteral("ubuntu iso")).d));
        }
        QTest::qWait(2000);
        QVERIFY2(srv.seen.size() - before < 150, qPrintable(QStringLiteral("%1 messages to the server").arg(srv.seen.size() - before)));
        delete s;
    }

    // ---- second review

    // a user lets us connect and asks for more: not every connection is his, and the lists he does not read
    // do not fill the memory
    void gA_connectionsWeMakeCountToo()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        a.plugin.setSharedFiles(manyFiles(100000));
        QVERIFY(a.up());
        srv.users.insert(QStringLiteral("mallory"), FakeServer::User());
        QTRY_VERIFY_WITH_TIMEOUT(srv.users[QStringLiteral("alice")].files > 0, 30000);
        QTcpServer hers;
        QVERIFY(hers.listen(QHostAddress::LocalHost, 0));
        QList<QTcpSocket *> got;
        connect(&hers, &QTcpServer::newConnection, &hers, [&] {
            while (QTcpSocket *s = hers.nextPendingConnection()) {
                s->setReadBufferSize(1000);   // asks, and does not read
                s->write(frame32(peer::SharesRequest));
                got << s;
            }
        });
        quint32 token = 1;
        for (int round = 0; round < 40; ++round) {
            for (int i = 0; i < 10; ++i)
                srv.send(QStringLiteral("alice"), srv::ConnectToPeer, Writer().str(QStringLiteral("mallory")).str(QStringLiteral("P")).u32(0x7f000001)
                                                                          .u32(hers.serverPort()).u32(token++).u8(0).u32(0).u32(0).d);
            QTest::qWait(60);
        }
        QTest::qWait(1500);
        QVERIFY2(a.plugin.linkCount() <= 10, qPrintable(QStringLiteral("%1 connections").arg(a.plugin.linkCount())));
        QVERIFY2(a.plugin.unsentBytes() < qint64(70) << 20, qPrintable(QStringLiteral("%1 MB wait to go out").arg(a.plugin.unsentBytes() >> 20)));
        // an honest user is served
        QVERIFY(b.up());
        QList<mx::BrowseEntry> list;
        bool end = false;
        QObject here;
        connect(&b.plugin, &mx::NetworkPlugin::browseResults, &here, [&](quint32, const mx::UserRef &, const QList<mx::BrowseEntry> &l, bool fin) { list << l; end = fin; });
        mx::UserRef u;
        u.net = mx::Net::Soulseek;
        u.id = u.name = QStringLiteral("alice");
        b.plugin.browse(1, u);
        QVERIFY(QTest::qWaitFor([&] { return end; }, 10000));
        QCOMPARE(list.size(), 100000);
        qDeleteAll(got);
    }

    // one host asks under one invented name after the other and hangs up at once: new users are still known
    void gB_oneHostDoesNotUseUpTheQuestions()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        a.addFile(QStringLiteral("x/one.iso"), gnuttest::makeTestData(1000, 9));
        a.share();
        QVERIFY(a.up() && b.up());
        QTRY_VERIFY(srv.users[QStringLiteral("alice")].port != 0 && srv.users[QStringLiteral("alice")].files > 0);
        {
            Stranger first(a.plugin.port());
            STRANGER_OR_SKIP(first);
        }
        int n = 0;
        QTimer more;
        connect(&more, &QTimer::timeout, &more, [&] {
            QTcpSocket s;
            s.bind(QHostAddress(QStringLiteral("127.0.0.2")), 0);
            s.connectToHost(QHostAddress::LocalHost, a.plugin.port());
            if (!s.waitForConnected(200)) return;
            s.write(frame8(1, Writer().str(QStringLiteral("eve%1").arg(n++)).str(QStringLiteral("P")).u32(0).d) + frame32(peer::UserInfoRequest));
            s.waitForBytesWritten(100);
        });
        more.start(10);
        QTest::qWait(3000);
        // nothing is cached about bob: he is new here
        gnuttest::MemDownloader d(1000);
        std::unique_ptr<mx::RangeSource> src(b.plugin.openSource(QStringLiteral("d"), {}, 1000, source(QStringLiteral("alice"), QStringLiteral("OctoMX\\x\\one.iso"))));
        d.addSource(src.get());
        QVERIFY2(QTest::qWaitFor([&] { return d.done(); }, 8000), qPrintable(src->stateText()));
        QVERIFY(n > 50);
    }

    // a popular search: hundreds of answerers wait for a connection, most cannot be reached. The user who
    // wants to send us a file comes first
    void gC_theUploaderComesBeforeTheAnswers()
    {
#ifndef Q_OS_LINUX
        QSKIP("needs a port that does not answer");
#else
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        b.settings.setValue(k::transfers::MaxUploads, 0);
        b.addFile(QStringLiteral("x/one.iso"), gnuttest::makeTestData(1000, 9));
        b.share();
        QVERIFY(a.up() && b.up());
        QTRY_VERIFY(srv.users[QStringLiteral("bob")].port != 0);
        std::unique_ptr<mx::RangeSource> src(a.plugin.openSource(QStringLiteral("d"), {}, 1000, source(QStringLiteral("bob"), QStringLiteral("OctoMX\\x\\one.iso"))));
        src->open();
        QTRY_COMPARE_WITH_TIMEOUT(src->state(), mx::RangeSource::Queued, 8000);
        QTcpServer full;
        full.setListenBacklogSize(1);
        QVERIFY(full.listen(QHostAddress::LocalHost, 0));
        full.pauseAccepting();
        std::vector<std::unique_ptr<QTcpSocket>> fill;
        for (int i = 0; i < 4; ++i) {
            fill.push_back(std::make_unique<QTcpSocket>());
            fill.back()->connectToHost(QHostAddress::LocalHost, full.serverPort());
        }
        QTest::qWait(300);
        auto ask = [&](const QString &who, char type, quint16 port, quint32 token, quint32 ip) {
            srv.send(QStringLiteral("alice"), srv::ConnectToPeer, Writer().str(who).str(QByteArray(1, type)).u32(ip).u32(port).u32(token).u8(0).u32(0).u32(0).d);
        };
        for (quint32 i = 0; i < 600; ++i) ask(QStringLiteral("ans%1").arg(i), 'P', full.serverPort(), i + 1, 0x7f000101 + i);
        QTest::qWait(500);
        QTcpServer good;
        QVERIFY(good.listen(QHostAddress::AnyIPv4, 0));
        // he also answered the search, twice: those wait, the file does not
        ask(QStringLiteral("bob"), 'P', full.serverPort(), 5001, 0x7f000001);
        ask(QStringLiteral("bob"), 'P', full.serverPort(), 5002, 0x7f000001);
        ask(QStringLiteral("bob"), 'P', full.serverPort(), 5003, 0x7f000001);
        ask(QStringLiteral("bob"), 'F', good.serverPort(), 5004, 0x7f000001);
        QVERIFY(QTest::qWaitFor([&] { return good.hasPendingConnections(); }, 4000));
#endif
    }

    // a connection that ends does not keep what was never read
    void gD_aClosedConnectionKeepsNothing()
    {
        QTcpServer srv;
        QVERIFY(srv.listen(QHostAddress::LocalHost, 0));
        auto *out = new QTcpSocket;
        QObject owner;
        auto *l = new PeerLink(out, true, false, &owner);
        l->sendInitOnConnect(frame8(1, Writer().str(QStringLiteral("x")).str(QStringLiteral("P")).u32(0).d), QStringLiteral("y"), 'P');
        out->connectToHost(QHostAddress::LocalHost, srv.serverPort());
        QVERIFY(QTest::qWaitFor([&] { return l->isReady() && srv.hasPendingConnections(); }, 5000));
        QTcpSocket *in = srv.nextPendingConnection();
        in->setReadBufferSize(1000);
        l->send(peer::SharesResponse, QByteArray(30 << 20, 'x'));
        QTest::qWait(200);
        QVERIFY(l->pendingBytes() > (10 << 20));
        const QPointer<QTcpSocket> sock(out);
        l->close();
        QVERIFY2(QTest::qWaitFor([&] { return sock.isNull(); }, 2000), "30 MB nobody reads stay in memory");
        // a short answer still goes out before the end
        auto *two = new QTcpSocket;
        auto *m = new PeerLink(two, true, false, &owner);
        m->sendInitOnConnect(frame8(1, Writer().str(QStringLiteral("x")).str(QStringLiteral("P")).u32(0).d), QStringLiteral("y"), 'P');
        two->connectToHost(QHostAddress::LocalHost, srv.serverPort());
        QVERIFY(QTest::qWaitFor([&] { return m->isReady() && srv.hasPendingConnections(); }, 5000));
        QTcpSocket *in2 = srv.nextPendingConnection();
        m->send(peer::UploadDenied, QByteArray(2000, 'd'));
        m->close();
        QByteArray all;
        QVERIFY(QTest::qWaitFor([&] { all += in2->readAll(); return all.endsWith("ddd") && all.size() > 2000; }, 3000));
    }

    // the share list changes: somebody who asks with the name a folder had before still gets the file
    void gE_folderNamesOfBefore()
    {
        QList<mx::SharedFile> l = manyFiles(3, 2);
        l[0].path = QStringLiteral("/a/Live/one.mp3"); l[0].name = QStringLiteral("one.mp3");
        l[1].path = QStringLiteral("/b/Live/two.mp3"); l[1].name = QStringLiteral("two.mp3");
        l[2].path = QStringLiteral("/b/Live/one.mp3"); l[2].name = QStringLiteral("one.mp3");
        ShareIndex alone, both, three;
        alone.set({l[0]});
        both.set({l[0], l[1]});
        three.set(l);
        const QString plain = QStringLiteral("OctoMX\\Live\\one.mp3");
        QVERIFY(alone.find(plain));
        QVERIFY2(both.find(plain), "a second folder of that name took the first one's files away");
        QCOMPARE(both.find(plain)->file.path, l[0].path);
        QVERIFY(!three.find(plain));                   // two files now: which one is not known
        // and back: the second folder is gone, the name with the suffix still means the same file
        const QString suffixed = both.findFile(l[0].path)->path;
        QVERIFY(suffixed != plain);
        QVERIFY(alone.find(suffixed));
        QVERIFY(!alone.find(QStringLiteral("OctoMX\\Live (000000)\\one.mp3")));
        QVERIFY(!both.find(QStringLiteral("/a/Live/one.mp3")));
    }

    // a router or container that shows its own local address for everybody who connects: the first honest
    // user is no liar because of that, and the others are not refused for it
    void gF_rewrittenAddresses()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        a.plugin.testLan = 0x7f0009;   // 127.0.9.x is a local network here
        QVERIFY(a.up() && b.up());
        QTRY_VERIFY(srv.users[QStringLiteral("alice")].port != 0);
        QList<mx::SearchHit> hits;
        QObject here;
        connect(&a.plugin, &mx::NetworkPlugin::searchHits, &here, [&](quint32, const QList<mx::SearchHit> &h) { hits << h; });
        mx::SearchQuery q;
        q.id = 1;
        q.text = QStringLiteral("ubuntu iso");
        a.plugin.search(q);
        QTRY_COMPARE(srv.searches.size(), 1);
        for (int i = 0; i < 4; ++i) {   // everybody seems to be the router
            const QString who = QStringLiteral("user%1").arg(i);
            srv.users.insert(who, FakeServer::User());
            srv.realIp.insert(who, 0xc6336401 + quint32(i));   // 198.51.100.x
            Stranger s(a.plugin.port(), "127.0.9.1");
            STRANGER_OR_SKIP(s);
            s.hello(who);
            s.send(peer::UserInfoRequest, QByteArray());
            QTest::qWait(250);
        }
        Stranger s(a.plugin.port(), "127.0.9.1");
        STRANGER_OR_SKIP(s);
        Writer w;
        w.str(QStringLiteral("user9")).u32(srv.lastToken).u32(1).u8(1).str(QStringLiteral("x\\ubuntu desktop.iso")).u64(1000).str(QByteArray()).u32(0).u8(1).u32(1).u32(0);
        s.hello(QStringLiteral("user9"));
        s.send(peer::SearchResponse, deflateZ(w.d));
        QVERIFY2(QTest::qWaitFor([&] { return !hits.isEmpty(); }, 4000), "everybody behind that address is refused");
        // nobody can prove who he is that way: the others are told that we cannot be reached, so they ask
        // through the server and we connect to them
        QTRY_COMPARE_WITH_TIMEOUT(int(srv.users[QStringLiteral("alice")].port), 0, 4000);
    }

    // ---------------------------------------------------------------- third review, and the table of the limits
    // twelve small files for a user nobody can connect to: every file comes back through the server
    void hG_manyFilesToAClosedPort()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        srv.unreachable << QStringLiteral("bob");
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        for (int i = 0; i < 12; ++i) a.addFile(QStringLiteral("x/%1.iso").arg(i), gnuttest::makeTestData(5000, i));
        a.share();
        QVERIFY(a.up() && b.up());
        QTRY_VERIFY(srv.users[QStringLiteral("alice")].port != 0 && srv.users[QStringLiteral("alice")].files > 0);
        std::vector<std::unique_ptr<gnuttest::MemDownloader>> d;
        std::vector<std::unique_ptr<mx::RangeSource>> src;
        for (int i = 0; i < 12; ++i) {
            d.push_back(std::make_unique<gnuttest::MemDownloader>(5000));
            src.emplace_back(b.plugin.openSource(QStringLiteral("d%1").arg(i), {}, 5000, source(QStringLiteral("alice"), QStringLiteral("OctoMX\\x\\%1.iso").arg(i))));
            d.back()->addSource(src.back().get());
        }
        auto done = [&] { int n = 0; for (const auto &x : d) if (x->done()) ++n; return n; };
        QVERIFY2(QTest::qWaitFor([&] { return done() == 12; }, 15000), qPrintable(QStringLiteral("%1 of 12").arg(done())));
    }

    // one host, five accounts that each have a file in our queue, and they let us connect to nowhere
    void hI_oneHostWithFiveAccounts()
    {
#ifndef Q_OS_LINUX
        QSKIP("needs a port that does not answer");
#else
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        a.settings.setValue(k::transfers::MaxUploads, 0);
        const QList<mx::SharedFile> l = manyFiles(10);
        a.plugin.setSharedFiles(l);
        QVERIFY(a.up());
        QTRY_VERIFY(srv.users[QStringLiteral("alice")].files > 0);
        std::vector<std::unique_ptr<Stranger>> all;
        auto queueOne = [&](const QString &who, const char *from, quint32 ip) {
            srv.users.insert(who, FakeServer::User());
            srv.realIp.insert(who, ip);
            all.push_back(std::make_unique<Stranger>(a.plugin.port(), from));
            all.back()->hello(who);
            all.back()->send(peer::QueueUpload, Writer().str(QStringLiteral("OctoMX\\Folder 0\\") + l.at(0).name).d);
        };
        for (int i = 0; i < 5; ++i) queueOne(QStringLiteral("eve%1").arg(i), "127.0.0.2", 0x7f000002);
        queueOne(QStringLiteral("carol"), "127.0.0.4", 0x7f000004);
        STRANGER_OR_SKIP(*all.front());
        QTRY_COMPARE_WITH_TIMEOUT(a.plugin.uploads()->queued(), 6, 15000);
        QTcpServer full;
        full.setListenBacklogSize(1);
        QVERIFY(full.listen(QHostAddress::AnyIPv4, 0));
        full.pauseAccepting();
        std::vector<std::unique_ptr<QTcpSocket>> fill;
        for (int i = 0; i < 4; ++i) {
            fill.push_back(std::make_unique<QTcpSocket>());
            fill.back()->connectToHost(QHostAddress::LocalHost, full.serverPort());
        }
        QTest::qWait(300);
        quint32 token = 1;
        auto ask = [&](const QString &who, char type, quint16 port, quint32 ip) {
            srv.send(QStringLiteral("alice"), srv::ConnectToPeer, Writer().str(who).str(QByteArray(1, type)).u32(ip).u32(port).u32(token++).u8(0).u32(0).u32(0).d);
        };
        QTimer more;
        connect(&more, &QTimer::timeout, &more, [&] {
            for (int i = 0; i < 5; ++i)
                for (char type : {'P', 'F'}) ask(QStringLiteral("eve%1").arg(i), type, full.serverPort(), 0x7f000002);
        });
        more.start(20);
        QTest::qWait(1500);
        QTcpServer good, good2;
        QVERIFY(good.listen(QHostAddress::AnyIPv4, 0) && good2.listen(QHostAddress::AnyIPv4, 0));
        ask(QStringLiteral("bob"), 'P', good.serverPort(), 0x7f000003);      // a stranger
        ask(QStringLiteral("carol"), 'F', good2.serverPort(), 0x7f000004);   // a user we exchange files with
        QVERIFY2(QTest::qWaitFor([&] { return good2.hasPendingConnections(); }, 3000), "the partner waits");
        QVERIFY2(QTest::qWaitFor([&] { return good.hasPendingConnections(); }, 3000), "the stranger waits");
#endif
    }

    // a router hides who connects: a local address proves nothing then, also not for users at our own address
    void hJ_hiddenAddressesProveNothing()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        a.plugin.testLan = 0x7f0009;
        a.settings.setValue(k::transfers::MaxUploads, 0);
        const QList<mx::SharedFile> l = manyFiles(10);
        a.plugin.setSharedFiles(l);
        QVERIFY(a.up());
        QTRY_VERIFY(srv.users[QStringLiteral("alice")].files > 0);
        const quint16 port = a.plugin.port();
        for (int i = 0; i < 3; ++i) {
            const QString who = QStringLiteral("user%1").arg(i);
            srv.users.insert(who, FakeServer::User());
            srv.realIp.insert(who, 0xc6336401 + quint32(i));
            Stranger s(port, "127.0.9.1");
            STRANGER_OR_SKIP(s);
            s.hello(who);
            s.send(peer::UserInfoRequest, QByteArray());
            QTest::qWait(250);
        }
        QTRY_COMPARE_WITH_TIMEOUT(int(srv.users[QStringLiteral("alice")].port), 0, 4000);
        srv.users.insert(QStringLiteral("neighbour"), FakeServer::User());   // the server has him at 127.0.0.1, like alice
        Stranger s(port, "127.0.9.1");
        STRANGER_OR_SKIP(s);
        s.hello(QStringLiteral("neighbour"));
        s.send(peer::QueueUpload, Writer().str(QStringLiteral("OctoMX\\Folder 0\\") + l.at(0).name).d);
        QTest::qWait(1000);
        QCOMPARE(a.plugin.uploads()->queued(), 0);
        // and answers to a search come in as before, also from a user whose real address is known
        QList<mx::SearchHit> hits;
        QObject here;
        connect(&a.plugin, &mx::NetworkPlugin::searchHits, &here, [&](quint32, const QList<mx::SearchHit> &h) { hits << h; });
        mx::SearchQuery q;
        q.id = 1;
        q.text = QStringLiteral("ubuntu iso");
        a.plugin.search(q);
        QTRY_COMPARE(srv.searches.size(), 1);
        Stranger r(port, "127.0.9.1");
        r.hello(QStringLiteral("user0"));
        r.send(peer::SearchResponse, answer(QStringLiteral("user0"), srv.lastToken));
        QVERIFY(QTest::qWaitFor([&] { return !hits.isEmpty(); }, 4000));
    }

    // a popular search: hundreds of users answer, each from his own address, and most programs stay connected
    void hK_aPopularSearch_data()
    {
        QTest::addColumn<bool>("reachable");
        QTest::addColumn<int>("ms");
        QTest::addColumn<int>("total");
        QTest::newRow("they connect to us, 500 in 6 s") << true << 6000 << 500;
        QTest::newRow("they connect to us, 500 in 0.5 s") << true << 500 << 500;
        QTest::newRow("they connect to us, 1000 in 2.8 s") << true << 2800 << 1000;
        QTest::newRow("we connect to them, 500 in 6 s") << false << 6000 << 500;
        QTest::newRow("we connect to them, 500 in 0.5 s") << false << 500 << 500;
        QTest::newRow("we connect to them, 1000 in 2.8 s") << false << 2800 << 1000;
    }
    void hK_aPopularSearch()
    {
        QFETCH(bool, reachable);
        QFETCH(int, ms);
        QFETCH(int, total);
        ADDRESSES_OR_SKIP(0x7f010001, total);   // each user answers from his own address, also when we connect to him
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        a.plugin.timing.searchMs = 60000;
        QVERIFY(a.up());
        QSet<QString> got;
        QObject here;
        connect(&a.plugin, &mx::NetworkPlugin::searchHits, &here, [&](quint32, const QList<mx::SearchHit> &h) {
            for (const mx::SearchHit &x : h) got << x.sources.value(0).user.name;
        });
        mx::SearchQuery q;
        q.id = 1;
        q.text = QStringLiteral("ubuntu iso");
        q.maxResults = 2000;
        a.plugin.search(q);
        QTRY_COMPARE(srv.searches.size(), 1);
        QObject sockets;
        QTcpServer theirs;
        theirs.setListenBacklogSize(200);
        QVERIFY(theirs.listen(QHostAddress::AnyIPv4, 0));
        connect(&theirs, &QTcpServer::newConnection, &theirs, [&] {
            while (QTcpSocket *s = theirs.nextPendingConnection()) {
                s->setParent(&sockets);
                connect(s, &QTcpSocket::readyRead, s, [&, s] {
                    const QByteArray d = s->readAll().mid(5);   // length, 0, token
                    Reader r(d);
                    s->write(frame32(peer::SearchResponse, answer(QStringLiteral("user%1").arg(r.u32()), srv.lastToken)));
                });
            }
        });
        auto one = [&](int i) {
            const quint32 ip = 0x7f010001 + quint32(i);
            const QString who = QStringLiteral("user%1").arg(i);
            if (!reachable) {
                srv.send(QStringLiteral("alice"), srv::ConnectToPeer, Writer().str(who).str(QStringLiteral("P")).u32(ip).u32(theirs.serverPort()).u32(quint32(i)).u8(0).u32(0).u32(0).d);
                return;
            }
            auto *s = new QTcpSocket(&sockets);
            s->bind(QHostAddress(ip), 0);
            connect(s, &QTcpSocket::connected, s, [&srv, s, who] {
                s->write(frame8(1, Writer().str(who).str(QStringLiteral("P")).u32(0).d) + frame32(peer::SearchResponse, answer(who, srv.lastToken)));
            });
            s->connectToHost(QHostAddress::LocalHost, a.plugin.port());
        };
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < total;) {
            for (; i < total && i * qint64(ms) / total <= t.elapsed(); ++i) one(i);
            QTest::qWait(1);
        }
        (void)QTest::qWaitFor([&] { return got.size() == total; }, 8000);
        QVERIFY2(got.size() >= total * 98 / 100, qPrintable(QStringLiteral("%1 of %2 answers").arg(got.size()).arg(total)));
        QVERIFY(a.plugin.linkCount() <= 400);
    }

    // one machine with many addresses takes every place: five connections from each, and they are never idle. A new
    // user's download from us starts all the same
    void hM_manyAddressesHoldThePlaces_data()
    {
        QTest::addColumn<int>("hosts");
        QTest::addColumn<int>("how");
        QTest::addColumn<int>("per");
        QTest::addColumn<int>("waitMs");
        QTest::newRow("31 addresses, single bytes") << 31 << 0 << 5 << 3000;
        QTest::newRow("100 addresses, single bytes") << 100 << 0 << 5 << 3000;
        QTest::newRow("100 addresses, useless answers") << 100 << 1 << 5 << 3000;
        QTest::newRow("100 addresses, file connections") << 100 << 2 << 5 << 3000;
        QTest::newRow("31 addresses, questions") << 31 << 3 << 5 << 3000;
        // fifth review, P: who queued a file is somebody we exchange files with, but that protects only a few of
        // his connections; and more addresses than the limits table plans for, one connection each
        QTest::newRow("31 accounts that queued a file, questions") << 31 << 4 << 5 << 8000;
        QTest::newRow("160 addresses, one connection each, questions") << 160 << 3 << 1 << 8000;
        QTest::newRow("160 accounts that queued a file, one connection each") << 160 << 4 << 1 << 8000;
    }
    void hM_manyAddressesHoldThePlaces()
    {
        QFETCH(int, hosts);
        QFETCH(int, how);
        QFETCH(int, per);
        QFETCH(int, waitMs);
        ADDRESSES_OR_SKIP(0x7f020001, hosts);
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        a.addFile(QStringLiteral("x/one.iso"), gnuttest::makeTestData(1000, 9));
        a.addFile(QStringLiteral("x/two.iso"), gnuttest::makeTestData(1000, 8));
        a.share();
        a.plugin.checkPace.burst = 1000;   // the questions to the server pace them: here all are known soon
        QVERIFY(a.up() && b.up());
        QTRY_VERIFY(srv.users[QStringLiteral("alice")].port != 0 && srv.users[QStringLiteral("alice")].files > 0);
        QObject sockets;
        QList<QTcpSocket *> all;
        for (int n = 0; n < hosts * per; ++n) {
            const QString who = QStringLiteral("eve%1").arg(n % hosts);
            srv.users.insert(who, FakeServer::User());
            srv.realIp.insert(who, 0x7f020001 + quint32(n % hosts));
            auto *s = new QTcpSocket(&sockets);
            all << s;
            connect(s, &QTcpSocket::connected, s, [s, who, how] {
                s->write(frame8(1, Writer().str(who).str(how == 2 ? QStringLiteral("F") : QStringLiteral("P")).u32(0).d));
                if (how == 0) s->write(Writer().u32(5000).u32(peer::UserInfoRequest).d);
                if (how == 4) s->write(frame32(peer::QueueUpload, Writer().str(QStringLiteral("OctoMX\\x\\two.iso")).d));
            });
            s->bind(QHostAddress(0x7f020001 + quint32(n % hosts)), 0);
            s->connectToHost(QHostAddress::LocalHost, a.plugin.port());
        }
        QTimer more;
        connect(&more, &QTimer::timeout, &more, [&] {
            for (int n = 0; n < all.size(); ++n) {
                QTcpSocket *s = all.at(n);
                if (s->state() == QAbstractSocket::UnconnectedState) {   // thrown out: at once again
                    s->bind(QHostAddress(0x7f020001 + quint32(n % hosts)), 0);
                    s->connectToHost(QHostAddress::LocalHost, a.plugin.port());
                } else if (s->state() == QAbstractSocket::ConnectedState) {
                    if (how == 0) s->write("x", 1);
                    else if (how == 1) s->write(frame32(peer::SearchResponse, answer(QStringLiteral("eve"), 1)));
                    else if (how == 3 || how == 4) s->write(frame32(peer::UserInfoRequest));
                }
            }
        });
        more.start(400);
        QTest::qWait(waitMs);
        if (how == 4) QVERIFY(a.plugin.uploads()->knows(QStringLiteral("eve0")) || a.plugin.uploads()->knows(QStringLiteral("eve1")));
        gnuttest::MemDownloader d(1000);
        std::unique_ptr<mx::RangeSource> src(b.plugin.openSource(QStringLiteral("d"), {}, 1000, source(QStringLiteral("alice"), QStringLiteral("OctoMX\\x\\one.iso"))));
        d.addSource(src.get());
        QVERIFY2(QTest::qWaitFor([&] { return a.plugin.uploads()->knows(QStringLiteral("bob")); }, 10000), qPrintable(src->stateText()));
        if (how != 4) QVERIFY2(QTest::qWaitFor([&] { return d.done(); }, 10000), qPrintable(src->stateText()));
    }

    // somebody who wants a lot asks for all of it at once, on a new connection
    void hM_manyFilesAskedAtOnce()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        a.settings.setValue(k::transfers::MaxUploads, 0);
        const QList<mx::SharedFile> l = manyFiles(5000);
        a.plugin.setSharedFiles(l);
        QVERIFY(a.up());
        QTRY_VERIFY(srv.users[QStringLiteral("alice")].files > 0);
        srv.users.insert(QStringLiteral("bob"), FakeServer::User());
        Stranger s(a.plugin.port(), "127.0.0.1");
        s.hello(QStringLiteral("bob"));
        QByteArray d;
        for (const mx::SharedFile &f : l) d += frame32(peer::QueueUpload, Writer().str(QStringLiteral("OctoMX\\Folder 0\\") + f.name).d);
        s.s.write(d);
        QTRY_COMPARE_WITH_TIMEOUT(a.plugin.uploads()->queued(), 100, 8000);
        QVERIFY(!s.closed());
    }

    // a few users fill the queue: somebody new still gets a place
    void hN_aPlaceInAFullQueue()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        a.settings.setValue(k::transfers::MaxUploads, 0);
        const QList<mx::SharedFile> l = manyFiles(100);
        a.plugin.setSharedFiles(l);
        QVERIFY(a.up());
        QTRY_VERIFY(srv.users[QStringLiteral("alice")].files > 0);
        std::vector<std::unique_ptr<Stranger>> all;
        for (int i = 0; i < 6; ++i) {
            const QString who = QStringLiteral("user%1").arg(i);
            srv.users.insert(who, FakeServer::User());
            srv.realIp.insert(who, 0x7f000010 + quint32(i));
            all.push_back(std::make_unique<Stranger>(a.plugin.port(), ipText(0x7f000010 + quint32(i)).toLatin1().constData()));
            STRANGER_OR_SKIP(*all.back());
            all.back()->hello(who);
            for (int f = 0; f < (i < 5 ? 100 : 3); ++f)
                all.back()->send(peer::QueueUpload, Writer().str(QStringLiteral("OctoMX\\Folder 0\\") + l.at(f).name).d);
            QTest::qWait(300);
        }
        QTRY_COMPARE_WITH_TIMEOUT(a.plugin.uploads()->queued(), 500, 8000);
        QTRY_VERIFY(a.plugin.uploads()->place(QStringLiteral("user5"), QStringLiteral("OctoMX\\Folder 0\\") + l.at(2).name) > 0);
        QCOMPARE(all.back()->count(peer::UploadDenied), 0);
    }
};

QTEST_GUILESS_MAIN(TestSoulseekReview)
#include "tst_soulseek_review.moc"
