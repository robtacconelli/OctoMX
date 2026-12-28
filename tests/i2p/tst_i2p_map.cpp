// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of I2P from a router's own lines (this program plays the router, --router): the figures, the
// counters, the trackers, what an old, broken or very long line gives, the user's own router. And that reading the map
// sends nothing: not to the router, not to the bridge, not to anybody.
// [maps-618] The line of the fake router is made by the router's own state_line.h, and every word of it is read back:
// the format lives in one place. A temporary folder; the clock the router finds wrong. The parts are typed
// (mx/maps/i2p_map.h); the contacts of the networks come from the plugins (tests/core/tst_map_hub.cpp, i2p_overlay).
#include "fake_sam.h"
#include "net_record.h"
#include "state_line.h"

#include "mx/i2p.h"
#include "mx/maps/i2p_map.h"
#include "mx/network_map.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>

#include <cstdio>
#include <limits>
#include <iostream>
#include <string>

namespace k = mx::keys;
using mx::i2pmap::Router;
using mx::i2pmap::Reach;
using C = mx::i2pmap::Counter;

// [maps-618] a copy: called with a temporary map too
static mx::i2pmap::Figures figuresOf(const mx::NetworkMap &m)
{
    const auto *f = m.detail.get<mx::i2pmap::Figures>();
    return f ? *f : mx::i2pmap::Figures();
}

// the line of the fake router, made as the router makes it
static octomx_i2p::State state(bool clockWrong = false)
{
    octomx_i2p::State s;
    s.routers = 812;
    s.in = 6;
    s.out = 7;
    s.transit = 14;
    s.online = true;
    s.clockWrong = clockWrong;
    s.net = "firewalled";
    s.down = 9000;
    s.up = 8000;
    s.passed = 123456;
    return s;
}
static const std::string kLine = octomx_i2p::stateLine(state());

static void append(const std::string &line)
{
    QFile seen(QStringLiteral("seen.txt"));
    if (seen.open(QIODevice::Append)) seen.write(QByteArray::fromStdString(line) + '\n');
}

// writes down everything it is told; "bandwidth 99": it ends
static int router(bool clockWrong)
{
    std::string line;
    while (std::getline(std::cin, line) && !line.empty() && line != "\r") append(line);
    std::printf("sam 4321\n%s\n", octomx_i2p::stateLine(state(clockWrong)).c_str());
    std::fflush(stdout);
    while (std::getline(std::cin, line)) {
        append(line);
        if (line.rfind("bandwidth 99", 0) == 0) return 7;
    }
    return 0;
}

class TstI2pMap : public QObject {
    Q_OBJECT
    QTemporaryDir m_tmp;
    QString m_dir;
    QByteArray seen() const
    {
        QFile s(m_dir + QStringLiteral("/i2p/seen.txt"));
        return s.open(QIODevice::ReadOnly) ? s.readAll() : QByteArray();
    }

private slots:
    void init()
    {
        m_dir = m_tmp.path() + QStringLiteral("/i2p-map-test");
        QDir(m_dir).removeRecursively();
        QDir().mkpath(m_dir + QStringLiteral("/i2p"));
    }

    void lines()
    {
        const Router now = Router::fromLine(QString::fromStdString(kLine));
        QCOMPARE(now.routers, 812);
        QCOMPARE(now.tunnelsIn, 6);
        QCOMPARE(now.tunnelsOut, 7);
        QCOMPARE(now.transit, 14);
        QCOMPARE(now.downBytesPerSecond, 9000);
        QCOMPARE(now.upBytesPerSecond, 8000);
        QCOMPARE(now.passedBytes, 123456);
        QCOMPARE(now.reach, Reach::Firewalled);
        // an older router says less
        const Router old = Router::fromLine(QStringLiteral("state in=3 out=3 clock=ok"));
        QCOMPARE(old.tunnelsIn, 3);
        QCOMPARE(old.routers, -1);
        QCOMPARE(old.passedBytes, -1);
        QCOMPARE(old.reach, Reach::NotKnown);
        // broken ones: what is no number is not known
        const Router bad = Router::fromLine(QStringLiteral("state routers= in=-4 out=x transit=99999999999999999999 =5 net down==3 up=7"));
        for (const qint64 v : {bad.routers, bad.tunnelsIn, bad.tunnelsOut, bad.transit, bad.downBytesPerSecond}) QCOMPARE(v, -1);
        QCOMPARE(bad.upBytesPerSecond, 7);
        for (const QString &none : {QString(), QStringLiteral("sam 4321"), QStringLiteral("stated in=3"),
                                    QStringLiteral("state in=3 ") + QString(5000, QLatin1Char('x'))})
            QCOMPARE(Router::fromLine(none).tunnelsIn, -1);
    }

    void fromTheRouter()
    {
        mx::SimpleSettings s;
        s.setValue(QString(k::i2p::Enabled), true);
        s.setValue(QString(k::i2p::Trackers), QStringList{QStringLiteral("http://tracker.example.i2p/a"), QStringLiteral("http://tracker.example.i2p/a"),
                                                          QStringLiteral("http://192.0.2.7/announce"), QString()});
        mx::I2p i(&s, m_dir);
        QVERIFY(i.hasMap());
        QVERIFY(i.mapCounters().isEmpty());      // no router: a gap
        i.setProgram(QCoreApplication::applicationFilePath(), {QStringLiteral("--router")});
        i.setActive(true);
        QTRY_VERIFY(i.ready());
        const mx::NetworkMap m = i.networkMap();
        QVERIFY(m.detail.get<mx::i2pmap::Figures>());
        const Router &r = figuresOf(m).router;
        QCOMPARE(r.routers, 812);
        QCOMPARE(r.tunnelsIn, 6);
        QCOMPARE(r.tunnelsOut, 7);
        QCOMPARE(r.transit, 14);
        QCOMPARE(r.reach, Reach::Firewalled);
        QCOMPARE(r.passedBytes, 123456);
        QCOMPARE(r.downBytesPerSecond, 9000);
        QCOMPARE(r.upBytesPerSecond, 8000);
        QCOMPARE(figuresOf(m).ownRouter, false);
        QCOMPARE(i.status().state, mx::I2pStatus::Ready);   // [maps-618] L18: tunnels both ways, from the same reading
        QHash<int, qint64> levels;
        for (const mx::MapCounter &x : i.mapCounters()) {
            QVERIFY(x.level);
            levels.insert(x.key, x.value);
        }
        QCOMPARE(levels, (QHash<int, qint64>{{int(C::Routers), 812}, {int(C::TunnelsIn), 6}, {int(C::TunnelsOut), 7}, {int(C::Transit), 14}}));
        // [maps-618] review 4: read again with nothing new from the router: the same map (I2p reads no clock)
        QCOMPARE(i.networkMap(), m);
        // the trackers inside I2P, each once; the open one is none of them. No contact: those come from the plugins
        QCOMPARE(m.nodes.size(), 1);
        QCOMPARE(m.nodes.first().address, QStringLiteral("tracker.example.i2p"));
        QVERIFY(m.nodes.first().detail.get<mx::i2pmap::Node>());
        QCOMPARE(m.nodes.first().detail.get<mx::i2pmap::Node>()->kind, mx::i2pmap::Kind::Tracker);

        // the router ends: its figures go with it
        s.setValue(QString(k::i2p::PassKBps), 99);
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Error);
        QCOMPARE(figuresOf(i.networkMap()).router, Router());
        QVERIFY(i.mapCounters().isEmpty());
        i.setActive(false);
    }

    void readingSendsNothing()
    {
        mx::SimpleSettings s;
        s.setValue(QString(k::i2p::Enabled), true);
        s.setValue(QString(k::i2p::Trackers), QStringList{QStringLiteral("http://tracker.example.i2p/a")});
        mx::I2p i(&s, m_dir);
        i.setProgram(QCoreApplication::applicationFilePath(), {QStringLiteral("--router")});
        i.setActive(true);
        QTRY_VERIFY(i.ready());
        const QByteArray told = seen();
        QVERIFY(!told.isEmpty());
        netrecord::clear();
        for (int n = 0; n < 500; ++n) {
            QCOMPARE(figuresOf(i.networkMap()).router.routers, 812);
            QVERIFY(!i.mapCounters().isEmpty());
        }
        QTest::qWait(500);
        QCOMPARE(seen(), told);                  // the router was told nothing
        QCOMPARE(netrecord::all(), QStringList());
        i.setActive(false);
    }

    void ownRouter()
    {
        i2ptest::FakeSam sam;
        mx::SimpleSettings s;
        s.setValue(QString(k::i2p::Enabled), true);
        s.setValue(QString(k::i2p::OwnRouter), sam.address());
        mx::I2p i(&s, m_dir);
        i.setActive(true);
        QTRY_VERIFY(i.ready());
        netrecord::clear();
        const mx::NetworkMap m = i.networkMap();
        QCOMPARE(figuresOf(m).ownRouter, true);
        QCOMPARE(figuresOf(m).router, Router());   // it tells none of the others
        QVERIFY(i.mapCounters().isEmpty());
        QTest::qWait(200);
        QCOMPARE(netrecord::all(), QStringList());
        i.setActive(false);
    }

    // [maps-618] L20: a line as the router makes it (state_line.h, which main.cpp uses) gives back every figure, each
    // with a value of its own, and every way the router can be reached
    void theRoutersLine()
    {
        octomx_i2p::State s;
        s.routers = 1001;
        s.in = 1002;
        s.out = 1003;
        s.transit = 1004;
        s.down = 1005;
        s.up = 1006;
        s.passed = 1007;
        const QList<QPair<const char *, Reach>> reach{{"ok", Reach::Open}, {"firewalled", Reach::Firewalled}, {"proxy", Reach::Proxy},
                                                      {"unknown", Reach::NotKnown}};
        for (const auto &r : reach) {
            s.net = r.first;
            const Router got = Router::fromLine(QString::fromStdString(octomx_i2p::stateLine(s)));
            QCOMPARE((QList<qint64>{got.routers, got.tunnelsIn, got.tunnelsOut, got.transit, got.downBytesPerSecond, got.upBytesPerSecond,
                                    got.passedBytes}),
                     (QList<qint64>{1001, 1002, 1003, 1004, 1005, 1006, 1007}));
            QCOMPARE(got.reach, r.second);
        }
    }

    // [maps-618] review 3: the line of a router that is not ours (an outside SAM router, or a broken one) is outside
    // data: whatever it holds gives numbers of 0 or more, or "not told" (-1), and a way of reach of the enum
    void hostileLines()
    {
        const QString huge = QStringLiteral("state routers=5 ") + QString(1024 * 1024, QLatin1Char('9'));
        const QStringList bad{
            QStringLiteral("state routers=99999999999999999999 in=-1 out=-9223372036854775808 transit=0x10 down=1e3 up=NaN passed= net=ok"),
            QStringLiteral("state routers=9223372036854775807 in=+7 out=\u0663 transit=5\u0000 down=\t up=7.5 passed=-0"),
            QStringLiteral("state net=FIREWALLED"), QStringLiteral("state net=proxy\u202E"), QStringLiteral("state net=3"), QStringLiteral("state net"),
            QStringLiteral("state ===== = in==3 \n out=4"), QStringLiteral("state ") + QString(990, QLatin1Char(' ')) + QStringLiteral("in=3"),
            huge, QStringLiteral("state in=3").repeated(200)};
        for (const QString &line : bad) {
            const Router r = Router::fromLine(line);
            for (const qint64 v : {r.routers, r.tunnelsIn, r.tunnelsOut, r.transit, r.downBytesPerSecond, r.upBytesPerSecond, r.passedBytes})
                QVERIFY2(v >= -1, qPrintable(line.left(80)));
            QVERIFY(r.reach == Reach::NotKnown || r.reach == Reach::Open || r.reach == Reach::Firewalled || r.reach == Reach::Proxy);
        }
        const Router first = Router::fromLine(bad.at(0));
        QCOMPARE((QList<qint64>{first.routers, first.tunnelsIn, first.tunnelsOut, first.transit, first.downBytesPerSecond, first.upBytesPerSecond,
                                first.passedBytes}),
                 (QList<qint64>{-1, -1, -1, -1, -1, -1, -1}));
        QCOMPARE(first.reach, Reach::Open);
        const Router second = Router::fromLine(bad.at(1));
        QCOMPARE(second.routers, std::numeric_limits<qint64>::max());   // a number, however large: the view says it as it is
        QCOMPARE(second.tunnelsIn, 7);
        QCOMPARE(second.tunnelsOut, -1);       // a digit that is no ASCII digit is no number
        QCOMPARE(second.passedBytes, 0);
        for (int i = 2; i < 6; ++i) QCOMPARE(Router::fromLine(bad.at(i)).reach, Reach::NotKnown);   // only the router's own words
        QCOMPARE(Router::fromLine(bad.at(7)).tunnelsIn, 3);   // 1000 characters are read
        QCOMPARE(Router::fromLine(huge), Router());           // longer is not read at all
        QCOMPARE(Router::fromLine(bad.at(9)), Router());
    }

    // [maps-review] C: the reader is total: 200,000 lines of random bytes and of random words of the router's own
    // (under ASan/UBSan in the review) give bounded values and a known enum, and never crash
    void randomLines()
    {
        QRandomGenerator rng(618);
        const char *words[] = {"state", "routers=", "in=", "out=", "transit=", "down=", "up=", "passed=", "net=", "ok", "firewalled",
                               "proxy", "=", " ", "-", "+", "9", "0", "99999999999999999999", "\xc3\xa9", "\xe2\x80\xae", "\x00", "\n"};
        for (int i = 0; i < 200000; ++i) {
            QByteArray b;
            if (i % 2) {
                const int n = int(rng.bounded(1300));
                b.resize(n);
                for (int k = 0; k < n; ++k) b[k] = char(rng.bounded(256));
                if (i % 4 == 1) b.prepend("state ");
            } else {
                b = "state ";
                for (int k = int(rng.bounded(60)); k > 0; --k) b += words[rng.bounded(int(sizeof(words) / sizeof(words[0])))];
            }
            const Router r = Router::fromLine(QString::fromUtf8(b));
            for (const qint64 v : {r.routers, r.tunnelsIn, r.tunnelsOut, r.transit, r.downBytesPerSecond, r.upBytesPerSecond, r.passedBytes})
                QVERIFY2(v >= -1, b.toHex().constData());
            QVERIFY(int(r.reach) <= int(Reach::Proxy));
        }
    }

    // [maps-618] review 6: the trackers of the I2P tab come from the settings only (i2p/trackers), never from a
    // torrent, and each is its host alone: no passkey of the path or the query, no user of the address, no line break
    // or turn of direction, nothing longer than a map's text; an address outside I2P is no tracker of it
    void hostileTrackers()
    {
        mx::SimpleSettings s;
        s.setValue(QString(k::i2p::Enabled), true);
        const QString longHost = QString(300, QLatin1Char('a')) + QStringLiteral(".i2p");
        s.setValue(QString(k::i2p::Trackers),
                   QStringList{QStringLiteral("http://tracker.example.i2p/announce.php?passkey=SECRETKEY1"),
                               QStringLiteral("http://user:SECRETKEY2@second.example.i2p/a/SECRETKEY3/announce"),
                               QStringLiteral("http://bad\nline.example.i2p/a"), QStringLiteral("http://turn\u202Eed.example.i2p/a"),
                               QStringLiteral("http://") + longHost + QStringLiteral("/a"), QStringLiteral("http://192.0.2.7/x.i2p"),
                               QStringLiteral("http://example.org/announce?.i2p"), QStringLiteral("udp://third.example.i2p:6969/SECRETKEY4")});
        mx::I2p i(&s, m_dir);
        const mx::NetworkMap m = i.networkMap();
        QStringList addresses;
        for (const mx::MapNode &n : m.nodes) {
            for (const QString &x : {n.id, n.address, n.name}) {
                QVERIFY2(!x.contains(QStringLiteral("SECRETKEY")) && !x.contains(QStringLiteral("user")), qPrintable(x));
                QVERIFY2(x == mx::mapText(x), qPrintable(x));   // no control character, no turn of direction
                QVERIFY2(x.size() <= mx::kMapTextMax, qPrintable(x));
            }
            QVERIFY2(n.address.endsWith(QLatin1String(".i2p")), qPrintable(n.address));
            QVERIFY(n.name.isEmpty());
            addresses << n.address;
        }
        qInfo() << "the trackers of the tab:" << addresses;
        QVERIFY(addresses.contains(QStringLiteral("tracker.example.i2p")));
        QVERIFY(addresses.contains(QStringLiteral("second.example.i2p")));
        QVERIFY(addresses.contains(QStringLiteral("third.example.i2p")));
        QVERIFY(!addresses.contains(longHost.left(mx::kMapTextMax)));   // a host too long for the map is left out, not cut
    }

    // [maps-618] L18: the router says the clock is off: the state says so, whatever the tunnels
    void theClockIsOff()
    {
        mx::SimpleSettings s;
        s.setValue(QString(k::i2p::Enabled), true);
        mx::I2p i(&s, m_dir);
        i.setProgram(QCoreApplication::applicationFilePath(), {QStringLiteral("--router"), QStringLiteral("--clock-wrong")});
        i.setActive(true);
        QTRY_COMPARE(i.status().state, mx::I2pStatus::Error);
        QVERIFY2(i.status().text.contains(QStringLiteral("clock")), qPrintable(i.status().text));
        QCOMPARE(figuresOf(i.networkMap()).router.tunnelsIn, 6);   // the figures all the same
        i.setActive(false);
    }
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (app.arguments().contains(QStringLiteral("--router"))) return router(app.arguments().contains(QStringLiteral("--clock-wrong")));
    TstI2pMap t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_i2p_map.moc"
