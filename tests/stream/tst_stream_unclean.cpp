// SPDX-License-Identifier: GPL-3.0-or-later
// [i77-618] Issue 77: OctoMX 6.17 stood still for minutes, again and again, at the starts after an unclean stop. The
// start of the user's sessions, here with the real core (engine, library, stream service) and the real BitTorrent
// plugin, offline on 127.0.0.1: twelve downloads, ten of them torrents with half of their data, the last session not
// closed (the running mark left), every sync of a file or folder made slow on every thread (mx::durable::setSlowSyncForTests:
// a disk busy with the checks that such a start runs; the BitTorrent worker slow with it) and every question for the
// real path of a shared file too (BtPlugin::setSlowPathsForTests). The event loop of the window's thread is watched from the moment the
// core starts until 40 s later (the clean of the stream caches runs at the library's first scan and again 15 s later):
// no stretch without a turn may reach the bound. Before (6.16, 6.17), the clean of the stream caches asked the
// BitTorrent worker for each torrent row with a blocking call (Download::diskPlan(true), fileOrigins), and each of
// those waited for whatever the worker did: its synced writes of the checks.
//
// Environment: MX_UNCLEAN_SLOW_MS (default 2000): the time each sync takes; MX_UNCLEAN_WHERE ("all" (default): every
// thread; "worker": the syncs of the other threads only, as the first measures of the issue); MX_UNCLEAN_PATH_US
// (default 2000): each question for a real path; MX_UNCLEAN_WATCH_S (default 40): how long the start is watched.
#include <QtTest/QTest>

#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>

#include "bt_plugin.h"
#include "bt_plugin_impl.h"
#include "mx/durable_file.h"
#include "mx/stall_watch.h"
#include "stream_support.h"

using namespace mx;
using namespace mx::stest;

namespace {

constexpr qint64 MiB = 1024 * 1024;
constexpr int kTorrents = 10;
constexpr int kBoundMs = 1500;   // what the event loop may stand still once in that start

QByteArray makeTorrent(const QString &root, int pieceSize, const QString &name)
{
    std::vector<lt::create_file_entry> files;
    const QString top = QFileInfo(root).fileName();
    files.emplace_back(QDir::toNativeSeparators(top + QLatin1Char('/') + name).toStdString(), QFileInfo(root + QLatin1Char('/') + name).size());
    lt::create_torrent ct(std::move(files), pieceSize, lt::create_torrent::v1_only);
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(QFileInfo(root).absolutePath()).toStdString());
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    return QByteArray(out.data(), int(out.size()));
}

bool writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

void localBt(Settings *s)
{
    namespace k = keys;
    s->setValue(QString(k::bt::Dht), false);
    s->setValue(QString(k::bt::Lsd), false);
    s->setValue(QString(k::connection::Upnp), false);
    s->setValue(QString(k::connection::NatPmp), false);
    s->setValue(QString(k::connection::Ipv6), false);
    s->setValue(QString(k::bt::ListenPort), 0);
    s->setValue(QString(k::bt::ExtraTrackers), QStringList());
    s->setValue(QString(k::bt::SeedRatioLimit), 0.0);
}

// the log lines that say where the start is, with their time
struct Marks {
    QElapsedTimer clock;
    QMutex mutex;
    QList<QPair<qint64, QString>> lines;
};
Marks *g_marks = nullptr;
QtMessageHandler g_previous = nullptr;

void capture(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (g_marks && (msg.contains(QLatin1String("scan done:")) || msg.contains(QLatin1String("the stream caches of earlier runs"))
                    || msg.startsWith(QLatin1String("octomx: ")) || msg.contains(QLatin1String("not closed properly")))) {
        QMutexLocker l(&g_marks->mutex);
        g_marks->lines << qMakePair(g_marks->clock.elapsed(), msg);
    }
    if (g_previous) g_previous(type, ctx, msg);
}

// every stretch of the event loop without a turn from now on (>= 300 ms), with where it began
class Gaps {
public:
    explicit Gaps(const QElapsedTimer &clock) : m_clock(clock)
    {
        m_last = m_clock.elapsed();
        m_timer.setInterval(10);
        QObject::connect(&m_timer, &QTimer::timeout, [this] {
            const qint64 now = m_clock.elapsed();
            if (now - m_last >= 300) gaps << qMakePair(m_last, now - m_last);
            m_last = now;
        });
        m_timer.start();
    }
    qint64 longest() const
    {
        qint64 l = 0;
        for (const auto &g : gaps) l = qMax(l, g.second);
        return l;
    }
    QList<QPair<qint64, qint64>> gaps;   // (began, ms)

private:
    const QElapsedTimer &m_clock;
    QTimer m_timer;
    qint64 m_last = 0;
};

} // namespace

class TstStreamUnclean : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { g_previous = qInstallMessageHandler(capture); }
    void cleanupTestCase() { qInstallMessageHandler(g_previous); }
    void startAfterAnUncleanStopTurns();
};

void TstStreamUnclean::startAfterAnUncleanStopTurns()
{
#ifndef MX_DISK_TEST_HOOKS
    QSKIP("needs the test seams (MX_TEST_HOOKS)");
#else
    const int slowMs = qEnvironmentVariableIsSet("MX_UNCLEAN_SLOW_MS") ? qEnvironmentVariableIntValue("MX_UNCLEAN_SLOW_MS") : 2000;
    const bool all = qgetenv("MX_UNCLEAN_WHERE") != "worker";
    const int pathUs = qEnvironmentVariableIsSet("MX_UNCLEAN_PATH_US") ? qEnvironmentVariableIntValue("MX_UNCLEAN_PATH_US") : 2000;
    const int watchS = qEnvironmentVariableIsSet("MX_UNCLEAN_WATCH_S") ? qEnvironmentVariableIntValue("MX_UNCLEAN_WATCH_S") : 40;
    StreamEnv env(QStringLiteral("unclean"));
    env.configure = [](Settings *s) { localBt(s); };
    const QString incoming = env.root + QStringLiteral("/incoming");
    // the first session: the downloads, each torrent with half of its data in its folder
    QStringList torrents;
    for (int i = 0; i < kTorrents; ++i) {
        const QString name = QStringLiteral("Sample Show %1").arg(i + 1, 2, 10, QLatin1Char('0'));
        const QString seed = env.root + QStringLiteral("/seed/") + name;
        const QByteArray data = randomBytes(int(4 * MiB + 1234 * i), 7700 + i);
        QVERIFY(writeFile(seed + QLatin1Char('/') + name + QStringLiteral(".mkv"), data));
        const QByteArray t = makeTorrent(seed, 256 * 1024, name + QStringLiteral(".mkv"));
        const QString tf = env.root + QStringLiteral("/t%1.torrent").arg(i);
        QVERIFY(writeFile(tf, t));
        QVERIFY(writeFile(incoming + QLatin1Char('/') + name + QLatin1Char('/') + name + QStringLiteral(".mkv"), data.left(int(2 * MiB))));
        torrents << tf;
    }
    TestPlugin *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    Q_UNUSED(ed)
    env.up({createBitTorrentPlugin()});
    for (const QString &tf : std::as_const(torrents)) {
        DownloadRequest r;
        r.uri = tf;
        r.saveDir = incoming;
        QVERIFY(!env.core->engine()->download(r).isEmpty());
    }
    for (int i = 0; i < 12 - kTorrents; ++i) {   // and two of eD2k without a source
        const QByteArray data = randomBytes(int(MiB + i), 7800 + i);
        DownloadRequest r;
        r.name = QStringLiteral("Sample Clip %1.avi").arg(i + 1);
        r.size = data.size();
        r.hashes = etest::hashesOf(data, 2);
        QVERIFY(!env.core->engine()->download(r).isEmpty());
    }
    QVERIFY(QTest::qWaitFor([&] {
        int half = 0;
        for (const TransferInfo &t : env.core->engine()->downloads()) half += t.done >= 2 * MiB - 256 * 1024 ? 1 : 0;
        return half == kTorrents;
    }, 60000));
    QTest::qWait(1500);
    env.down();
    // not closed: the running mark stays (as after a kill, a crash, a power cut)
    {
        QFile mark(DownloadEngine::runningMarkPath(env.profile));
        QVERIFY(mark.open(QIODevice::WriteOnly));
        mark.write("OctoMX is running (pid 1) since 2026-12-29T22:59:00\n");
    }
    // the second session, on a busy disk
    Marks marks;
    marks.clock.start();
    g_marks = &marks;
    mx::durable::setSlowSyncForTests(slowMs, all ? mx::durable::SlowAll : mx::durable::SlowOffMain);
    bt::BtPlugin::setSlowPathsForTests(pathUs);
    const int pathAsksBefore = bt::BtPlugin::pathAsksOnMainForTests();
    mx::stallwatch::start(1000);
    qint64 upMs = 0;
    {
        Gaps gaps(marks.clock);
        const qint64 before = marks.clock.elapsed();
        env.up({createBitTorrentPlugin()});
        upMs = marks.clock.elapsed() - before;
        QTest::qWait(watchS * 1000);
        mx::stallwatch::stop();
        mx::durable::setSlowSyncForTests(0);
        bt::BtPlugin::setSlowPathsForTests(0);
        g_marks = nullptr;
        qInfo("each sync %d ms (%s), each real path %d us; the core's start took %lld ms; syncs on the window's thread: %d, "
              "real paths asked there: %d", slowMs, all ? "every thread" : "the workers' only", pathUs, static_cast<long long>(upMs),
              mx::durable::slowSyncsOnMainForTests(), bt::BtPlugin::pathAsksOnMainForTests() - pathAsksBefore);
        for (const auto &m : std::as_const(marks.lines)) qInfo("at %6lld ms: %s", static_cast<long long>(m.first), qPrintable(m.second.left(400)));
        for (const auto &g : std::as_const(gaps.gaps))
            qInfo("the event loop stood still from %6lld ms for %5lld ms", static_cast<long long>(g.first), static_cast<long long>(g.second));
        const qint64 longest = qMax(gaps.longest(), upMs);
        qInfo("the longest stretch without a turn: %lld ms (%lld stretches of 300 ms or more)", static_cast<long long>(longest),
              static_cast<long long>(gaps.gaps.size()));
        QVERIFY2(longest < kBoundMs, qPrintable(QStringLiteral("the window's thread stood still %1 ms at the start").arg(longest)));
    }
    env.down();
#endif
}

QTEST_MAIN(TstStreamUnclean)
#include "tst_stream_unclean.moc"
