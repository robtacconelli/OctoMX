// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine tests: [iss-3] a state the user chooses in the Transfers menu (download order,
// priority, pause / resume, AFS / AEQ, source priority) is reported at once: the transferChanged
// that carries it is emitted before the call returns, for every network, so the list, the next menu
// and the buttons show what was asked even while the network applies it (the torrent backend, a
// source that is busy). Before iss-3 a change of the order flags alone was never reported (they were
// not part of the signature that decides whether a row changed) and AFS / AEQ / priority waited for
// the next one-second tick. The test measures the delay per network and prints it.
#include <QtCore/QElapsedTimer>
#include <QtTest/QtTest>

#include "engine_env.h"

using namespace mx;
using namespace mx::etest;

namespace {
constexpr qint64 MiB = 1024 * 1024;
}

class TstEngineUserState : public QObject {
    Q_OBJECT
private slots:
    void reportedAtOnce_data();
    void reportedAtOnce();
    void twoQuickChoices();
    void torrentOrderAtOnce();
};

namespace {

// The delay (ms) from the call until a transferChanged of `id` that satisfies `ok`; -1 = none
// within `waitMs`. 0 = emitted before the call returned.
int delayOf(DownloadEngine *e, const QString &id, const std::function<void()> &call,
            const std::function<bool(const TransferInfo &)> &ok, int waitMs = 2500)
{
    QElapsedTimer t;
    int got = -1;
    bool returned = false;
    QMetaObject::Connection c = QObject::connect(e, &TransferService::transferChanged, e, [&](const TransferInfo &x) {
        if (got < 0 && x.id == id && ok(x)) got = returned ? qMax(1, int(t.elapsed())) : 0;
    });
    t.start();
    call();
    returned = true;
    if (got < 0) (void)QTest::qWaitFor([&] { return got >= 0; }, waitMs);
    QObject::disconnect(c);
    return got;
}

} // namespace

void TstEngineUserState::reportedAtOnce_data()
{
    QTest::addColumn<int>("net");
    QTest::newRow("http") << int(Net::Http);
    QTest::newRow("ed2k") << int(Net::ED2K);
    QTest::newRow("gnutella") << int(Net::Gnutella);
    QTest::newRow("octomx") << int(Net::Overlay);
}

void TstEngineUserState::reportedAtOnce()
{
    QFETCH(int, net);
    Env env(QStringLiteral("us-%1").arg(net));
    auto *p = env.addPlugin(Net(net), NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(8 * MiB, 91);
    SourceConfig c;
    c.data = data;
    c.stallAfterBytes = true;   // a quiet download: nothing else changes the row after the start
    c.stallAt = 256 * 1024;
    const SearchSource s = p->addSource(QStringLiteral("src://bbb-%1").arg(net), c, QStringLiteral("debian%1").arg(net));
    env.engineUp();
    DownloadRequest r;
    r.name = QStringLiteral("big_buck_bunny_%1.mkv").arg(net);
    r.size = data.size();
    r.hashes = hashesOf(data, 1);
    r.sources << s;
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).done >= 256 * 1024, 10000);
    QTest::qWait(1500);   // the row has settled
    DownloadEngine *e = env.engine.get();
    QStringList table, late;
    auto check = [&](const char *what, const std::function<void()> &call, const std::function<bool(const TransferInfo &)> &ok) {
        const int ms = delayOf(e, id, call, ok);
        table << QStringLiteral("%1=%2").arg(QLatin1String(what), ms < 0 ? QStringLiteral("none in 2500 ms") : QStringLiteral("%1 ms").arg(ms));
        if (!ok(e->transfer(id)))   // the service itself has the value at once
            late << QStringLiteral("%1: not in transfer()").arg(QLatin1String(what));
        if (ms != 0)
            late << table.last();
    };
    check("sequential on", [&] { e->setSequentialDownload(id, true); }, [](const TransferInfo &x) { return x.sequential; });
    check("first and last on", [&] { e->setFirstLastPiecesFirst(id, true); }, [](const TransferInfo &x) { return x.firstLastFirst; });
    check("sequential off", [&] { e->setSequentialDownload(id, false); }, [](const TransferInfo &x) { return !x.sequential; });
    check("priority high", [&] { e->setPriority(id, 1); }, [](const TransferInfo &x) { return x.priority == 1; });
    check("afs 25", [&] { e->setAutoFindSources(id, 25); }, [](const TransferInfo &x) { return x.autoFindSourcesMin == 25; });
    check("aeq 7", [&] { e->setAutoEnterQueue(id, 7); }, [](const TransferInfo &x) { return x.autoEnterQueue == 7; });
    const QString sid = env.info(id).sources.value(0).id;
    if (!sid.isEmpty())
        check("source priority low", [&] { e->setSourcePriority(id, sid, -1); },
              [](const TransferInfo &x) { return !x.sources.isEmpty() && x.sources.first().priority == -1; });
    check("pause", [&] { e->pause(id); }, [](const TransferInfo &x) { return x.state == TransferState::Paused; });
    check("resume", [&] { e->resume(id); }, [](const TransferInfo &x) { return x.state != TransferState::Paused; });
    qInfo("%s: %s", qPrintable(netName(Net(net))), qPrintable(table.join(QStringLiteral(", "))));
    e->cancel(id, true);
    QVERIFY2(late.isEmpty(), qPrintable(QStringLiteral("not reported at once: ") + late.join(QStringLiteral(", "))));
}

void TstEngineUserState::twoQuickChoices()
{
    // chosen, then chosen again at once: the row shows on, then off, exactly once each, and stays off
    Env env(QStringLiteral("us-twice"));
    auto *p = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(4 * MiB, 92);
    SourceConfig c;
    c.data = data;
    c.stallAfterBytes = true;
    c.stallAt = 128 * 1024;
    const SearchSource s = p->addSource(QStringLiteral("https://mirror/ubuntu.iso"), c);
    env.engineUp();
    DownloadRequest r;
    r.name = QStringLiteral("ubuntu-24.04-desktop-amd64.iso");
    r.size = data.size();
    r.hashes = hashesOf(data, 1);
    r.sources << s;
    const QString id = env.engine->download(r);
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).done >= 128 * 1024, 10000);
    QTest::qWait(1200);
    QList<bool> seen;
    connect(env.engine.get(), &TransferService::transferChanged, this, [&](const TransferInfo &x) {
        if (x.id == id && (seen.isEmpty() || seen.last() != x.firstLastFirst)) seen << x.firstLastFirst;
    });
    env.engine->setFirstLastPiecesFirst(id, true);
    env.engine->setFirstLastPiecesFirst(id, false);
    QCOMPARE(seen, (QList<bool>{true, false}));
    QTest::qWait(1500);
    QCOMPARE(seen, (QList<bool>{true, false}));
    QVERIFY(!env.info(id).firstLastFirst);
    env.engine->cancel(id, true);
}

void TstEngineUserState::torrentOrderAtOnce()
{
    // BitTorrent: the backend gets the flags on its own time; the row shows them at once
    Env env(QStringLiteral("us-torrent"));
    FakeTorrentBackend be;
    const QByteArray data = randomBytes(8 * MiB, 93);
    const QString tid = be.makeTorrent(QStringLiteral("bbb.mkv"), {{QStringLiteral("bbb.mkv"), data}}, 256 * 1024);
    env.engineUp(&be);
    DownloadRequest r;
    r.name = QStringLiteral("bbb.mkv");
    r.size = data.size();
    r.hashes.btih = QByteArray::fromHex(tid.toLatin1());
    r.uri = QStringLiteral("magnet:?xt=urn:btih:%1&dn=bbb.mkv").arg(tid);
    SearchSource bt;
    bt.net = Net::BitTorrent;
    bt.uri = r.uri;
    r.sources << bt;
    const QString id = env.engine->download(r);
    QTRY_VERIFY_WITH_TIMEOUT(be.order.contains(tid), 5000);
    QTest::qWait(600);
    DownloadEngine *e = env.engine.get();
    const int seq = delayOf(e, id, [&] { e->setSequentialDownload(id, true); }, [](const TransferInfo &x) { return x.sequential; });
    const int fl = delayOf(e, id, [&] { e->setFirstLastPiecesFirst(id, true); }, [](const TransferInfo &x) { return x.firstLastFirst; });
    const int prio = delayOf(e, id, [&] { e->setPriority(id, -1); }, [](const TransferInfo &x) { return x.priority == -1; });
    qInfo("BitTorrent: sequential on=%d ms, first and last on=%d ms, priority low=%d ms (-1 = none in 2500 ms)", seq, fl, prio);
    const bool order = be.order.value(tid) == qMakePair(true, true);
    e->cancel(id, true);
    QCOMPARE(seq, 0);
    QCOMPARE(fl, 0);
    QCOMPARE(prio, 0);
    QVERIFY(order);
}

QTEST_MAIN(TstEngineUserState)
#include "tst_engine_userstate.moc"
