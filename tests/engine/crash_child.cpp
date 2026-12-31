// SPDX-License-Identifier: GPL-3.0-or-later
// [safe-1] crash_child: one download on a persistent profile, stopped by its parent
// (tst_engine_crash) in the middle in one of the ways a real program is stopped, started again,
// until the file is finished. The data comes from local fake sources (part-file stores) or a local
// libtorrent swarm (torrent stores); the program is the real DownloadEngine on a real database.
//
//   crash_child --root DIR --store ed2k|tth|whole|torrent|merged --size N --seed S --rate BPS
//               [--peer HOST:PORT --torrent FILE] [--stop none|quit|closenow|cut|cuthalf|cutdone|cutcomplete --after MS]
//
// Lines on stdout: "READY", "P <done> <size> <state> <status>", "DONE <sha1 hex> <path>",
// "ERROR <status>", "QUIT <ms>", "CUT <bytes zeroed>"; with cutdone / cutcomplete also "ALL <done> <state> <status>"
// (the row first shows all its bytes); "STATUS <state> <torrent paused> <sharing> <status>" right before DONE and "COMPLETE <state> <status>" (the row says Complete); with cuthalf (the cut
// --after ms after the row first shows half its bytes) "HALF <done> <state> <status>". SIGTERM / SIGINT / SIGHUP run the safe quit
// through mx::QuitSignals (the program's own handler) unless MX_CRASH_NO_SIGNALS=1 (what a process
// without a handler does). MX_TEST_SLOW_WRITE_MS / MX_TEST_POWERCUT: see mx/durable_file.h.
// [crashlie-618] r2m: "BUSY <1|0|-1>" before STATUS (the engine keeps the file from the library); MX_CRASH_KILL_AFTER_DONE_MS
// adds "LATE <state> <torrent paused> <sharing> <busy> <status>"; MX_CRASH_QUIT_IN_CHECK=1 quits safely as soon as the row's
// check runs ("INCHECK"); "GAP <ms>" (from ALL to Complete) comes before COMPLETE (MX_TEST_MARK_SLOW_SYNC_MS: engine.cpp).
// r2n: MX_CRASH_SEED_TOGGLE=1: Pause and Resume of the row at DONE ("TOGGLED <its sharing before>").
//
// [i77c-618] crash_child --root DIR --lists remove --after MS: three partial eD2k downloads A, B, C, removed as
// "delete", "keep", "delete" while every sync off the window's thread takes 3 s (the engine's lists are written on
// their own thread), then SIGKILL MS later; "REMOVED <a> <b> <c>". crash_child --root DIR --lists check: the same
// profile started again; "STATE <id> <in the list> <kept> <in pending-deletes.json> <its part file there>" for each,
// after the deletes of the last session had their time.
// [i77c-618] round 4: crash_child --root DIR --lists late: download A finishes and is removed as "delete" while the window's
// thread takes the removal of its row late (MX_TEST_ROWGONE_LATE_MS, set by the parent): SIGKILL as soon as its file is
// gone, i.e. after the disposer's removal step and before the row left the database; "REMOVED <a>". The check is the same
#include <QtCore/QCommandLineParser>
#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QElapsedTimer>
#include <QtCore/QThread>
#include <QtCore/QTimer>

#include <csignal>
#include <cstdio>
#include <thread>   // [i77c-618] the kill of --lists late
#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include "bt_node.h"
#include "core/database.h"
#include "core/engine/download.h"   // [i77c-618] partPath()
#include "core/engine/engine.h"
#include "core/upload_tracker.h"
#include "engine_env.h"
#include "mx/durable_file.h"
#include "mx/quit_signals.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "mxhash/ed2k.h"
#include "mxhash/tiger_tree.h"

using namespace mx;
using namespace mx::etest;

namespace {
void say(const QString &s)
{
    const QByteArray b = s.toUtf8() + '\n';
    fwrite(b.constData(), 1, size_t(b.size()), stdout);
    fflush(stdout);
}
} // namespace

// [i77c-618] the syncs of the threads that are not the window's made slow while g_slowSyncMs > 0 (QSaveFile's commit:
// the engine's lists); Linux: the C library's calls are taken here
#if defined(Q_OS_LINUX)
#include <dlfcn.h>
#include <unistd.h>
#include <atomic>
namespace {
std::atomic<int> g_slowSyncMs{0};
void slowSync()
{
    const int ms = g_slowSyncMs.load();
    const QCoreApplication *app = QCoreApplication::instance();
    if (ms > 0 && app && QThread::currentThread() != app->thread()) usleep(useconds_t(ms) * 1000);
}
} // namespace
extern "C" {
int fsync(int fd)
{
    static const auto fn = reinterpret_cast<int (*)(int)>(dlsym(RTLD_NEXT, "fsync"));
    slowSync();
    return fn(fd);
}
int fdatasync(int fd)
{
    static const auto fn = reinterpret_cast<int (*)(int)>(dlsym(RTLD_NEXT, "fdatasync"));
    slowSync();
    return fn(fd);
}
}
#endif

namespace {

QByteArray sha1OfFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash h(QCryptographicHash::Sha1);
    h.addData(&f);
    return h.result();
}

QList<QByteArray> tthLeaves(const QByteArray &data, qint64 unit)
{
    QList<QByteArray> out;
    for (qint64 off = 0; off < data.size(); off += unit) {
        hash::TigerTree t;
        t.update(data.mid(int(off), int(qMin<qint64>(unit, data.size() - off))));
        out << t.finish();
    }
    return out;
}

// [i77c-618] see the head of the file: --lists remove|check
int listsMain(QCoreApplication &app, const QString &root, const QString &phase, int after)
{
    constexpr qint64 P = hash::Ed2kHasher::PartSize;
    SimpleSettings settings;
    settings.setValue(QString(keys::transfers::IncomingDir), root + QStringLiteral("/incoming"));
    settings.setValue(QString(keys::transfers::IncompleteDir), root + QStringLiteral("/incomplete"));
    settings.setValue(QString(keys::transfers::MinFreeSpaceMB), 0);
    Database db;
    QString err;
    if (!db.open(root + QStringLiteral("/octomx.db"), &err)) {
        say(QStringLiteral("ERROR database: %1").arg(err));
        return 3;
    }
    UploadTracker uploads(&settings);
    auto *p = new TestPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    QList<DownloadRequest> reqs;
    for (int i = 0; i < 3; ++i) {
        const QByteArray data = randomBytes(3 * P + 100 + i, 900 + quint32(i));
        p->hashSetOnFind << qMakePair(P, ed2kParts(data));
        SourceConfig sc;
        sc.data = data;
        sc.bytesPerSec = 8 << 20;
        DownloadRequest r;
        r.name = QStringLiteral("Sample Show %1.bin").arg(QChar(u'A' + i));
        r.size = data.size();
        r.hashes = hashesOf(data, 2);
        r.sources = {p->addSource(QStringLiteral("ed2k://lists-%1").arg(i), sc, QStringLiteral("30.0.1.%1:4662").arg(i + 1))};
        reqs << r;
    }
    p->start();
    EngineContext ctx;
    ctx.settings = &settings;
    ctx.db = &db;
    ctx.uploads = &uploads;
    ctx.plugins = {p};
    ctx.profileDir = root;
    auto engine = std::make_unique<DownloadEngine>(ctx);
    engine->setTuning(fastTuning());
    engine->start();
    const QString idsFile = root + QStringLiteral("/lists-ids.txt");
    if (phase == QLatin1String("remove")) {
        QStringList ids, parts;
        for (const DownloadRequest &r : std::as_const(reqs)) ids << engine->download(r);
        if (!QTest::qWaitFor([&] {
                for (const QString &id : std::as_const(ids))
                    if (engine->transfer(id).done < P) return false;
                return true;
            }, 60000)) {
            say(QStringLiteral("ERROR the downloads did not start"));
            return 3;
        }
        for (const QString &id : std::as_const(ids)) {
            engine->pause(id);
            parts << engine->downloadObject(id)->partPath();
        }
        QTest::qWait(2500);   // their part files synced: the removals sync nothing of their own
        {
            QFile f(idsFile);
            if (!f.open(QIODevice::WriteOnly)) return 3;
            f.write((ids + parts).join(QLatin1Char('\n')).toUtf8());
        }
        QTest::qWait(200);
#if defined(Q_OS_LINUX)
        g_slowSyncMs = 3000;
#endif
        engine->removeDownload(ids.at(0), FileRemoval::Delete);
        engine->removeDownload(ids.at(1), FileRemoval::Keep);
        engine->removeDownload(ids.at(2), FileRemoval::Delete);
        say(QStringLiteral("REMOVED %1").arg(ids.join(QLatin1Char(' '))));
        QTimer::singleShot(after, &app, [] {
            say(QStringLiteral("KILL"));
#ifdef Q_OS_WIN
            TerminateProcess(GetCurrentProcess(), 9);
#else
            std::raise(SIGKILL);
#endif
        });
        return app.exec();
    }
    if (phase == QLatin1String("late")) {   // [i77c-618] round 4
        const QString id = engine->download(reqs.first());
        if (!QTest::qWaitFor([&] { return engine->transfer(id).state == TransferState::Completed; }, 60000)) {
            say(QStringLiteral("ERROR the download did not finish"));
            return 3;
        }
        const QString file = engine->transfer(id).savePath;
        QTest::qWait(1000);   // its records written: the removal is all that runs
        {
            QFile f(idsFile);
            if (!f.open(QIODevice::WriteOnly)) return 3;
            f.write(QStringList{id, file}.join(QLatin1Char('\n')).toUtf8());
        }
        // the kill comes from a thread of its own: the window's thread is busy (the test's stand-in) when the file goes
        std::thread([file] {
            QElapsedTimer w;
            w.start();
            while (QFileInfo::exists(file) && w.elapsed() < 60000) QThread::msleep(2);
            say(QFileInfo::exists(file) ? QStringLiteral("ERROR the file was not deleted") : QStringLiteral("KILL"));
#ifdef Q_OS_WIN
            TerminateProcess(GetCurrentProcess(), 9);
#else
            std::raise(SIGKILL);
#endif
        }).detach();
        engine->removeDownload(id, FileRemoval::Delete);
        say(QStringLiteral("REMOVED %1").arg(id));
        return app.exec();
    }
    QFile f(idsFile);
    if (!f.open(QIODevice::ReadOnly)) return 3;
    const QStringList l = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
    if (l.isEmpty() || l.size() % 2 != 0) return 3;
    const int n = int(l.size()) / 2;   // [i77c-618] round 4: ids, then their files
    QTest::qWait(5000);   // the deletes of the last session (fast tuning)
    const QByteArray pending = [&] {
        QFile pf(root + QStringLiteral("/pending-deletes.json"));
        return pf.open(QIODevice::ReadOnly) ? pf.readAll() : QByteArray();
    }();
    for (int i = 0; i < n; ++i) {
        const QString id = l.at(i);
        bool inList = false, kept = false;
        for (const TransferInfo &t : engine->downloads()) inList = inList || t.id == id;
        for (const TransferInfo &t : engine->keptDownloads()) kept = kept || t.id == id;
        say(QStringLiteral("STATE %1 %2 %3 %4 %5").arg(id).arg(int(inList)).arg(int(kept)).arg(int(pending.contains(id.toUtf8())))
                .arg(int(QFileInfo::exists(l.at(n + i)))));
    }
    engine->shutdown();
    engine.reset();
    db.close();
    delete p;
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCommandLineParser cl;
    for (const char *o : {"root", "store", "size", "seed", "rate", "peer", "torrent", "stop", "after", "lists"})
        cl.addOption(QCommandLineOption(QString::fromLatin1(o), QString(), QStringLiteral("v")));
    cl.process(app);
    const QString root = cl.value(QStringLiteral("root"));
    if (cl.isSet(QStringLiteral("lists")))   // [i77c-618]
        return listsMain(app, root, cl.value(QStringLiteral("lists")), cl.value(QStringLiteral("after")).toInt());
    const QString store = cl.value(QStringLiteral("store"));
    const qint64 size = cl.value(QStringLiteral("size")).toLongLong();
    const quint32 seed = cl.value(QStringLiteral("seed")).toUInt();
    const int rate = cl.value(QStringLiteral("rate")).toInt();
    const QString stop = cl.value(QStringLiteral("stop"));
    const int after = cl.value(QStringLiteral("after")).toInt();
    const bool torrent = store == QLatin1String("torrent") || store == QLatin1String("merged");
    if (root.isEmpty() || size <= 0) return 2;

    SimpleSettings settings;
    settings.setValue(QString(keys::transfers::IncomingDir), root + QStringLiteral("/incoming"));
    settings.setValue(QString(keys::transfers::IncompleteDir), root + QStringLiteral("/incomplete"));
    settings.setValue(QString(keys::transfers::MinFreeSpaceMB), 0);
    Database db;
    QString err;
    if (!db.open(root + QStringLiteral("/octomx.db"), &err)) {
        say(QStringLiteral("ERROR database: %1").arg(err));
        return 3;
    }
    UploadTracker uploads(&settings);
    const QString journalFile = root + QStringLiteral("/powercut.journal");
    durable::loadJournal(journalFile);   // what earlier runs wrote and never synced (MX_TEST_POWERCUT)

    const QByteArray data = (store == QLatin1String("torrent")) ? QByteArray() : randomBytes(size, seed);
    QList<NetworkPlugin *> plugins;
    DownloadRequest req;
    req.name = QStringLiteral("payload.bin");
    req.size = size;
    SourceConfig sc;
    sc.data = data;
    sc.bytesPerSec = rate;
    sc.maxPending = 4;
    sc.chunk = qBound(16 * 1024, rate / 25, 1 << 20);   // the fake source sends a chunk every 20 ms
    sc.pref = 1 << 20;
    std::unique_ptr<BtNode> node;
    if (store == QLatin1String("ed2k")) {
        auto *p = new TestPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        p->hashSetOnFind << qMakePair(qint64(hash::Ed2kHasher::PartSize), ed2kParts(data));
        req.hashes = hashesOf(data, 2);
        req.sources = {p->addSource(QStringLiteral("ed2k://crash"), sc, QStringLiteral("30.0.0.1:4662"))};
        plugins << p;
    } else if (store == QLatin1String("tth")) {
        auto *p = new TestPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        const qint64 unit = 1 << 20;
        const QList<QByteArray> leaves = tthLeaves(data, unit);
        p->hashSetKind = QStringLiteral("tth-leaves");
        p->hashSetOnFind << qMakePair(unit, leaves);
        req.hashes.tth = hash::TigerTree::rootFromLevel(leaves);
        req.sources = {p->addSource(QStringLiteral("http://30.0.0.2/uri-res/N2R?crash"), sc, QStringLiteral("30.0.0.2:6346"))};
        plugins << p;
    } else if (store == QLatin1String("whole")) {
        auto *p = new TestPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        req.hashes = hashesOf(data, 1);
        req.sources = {p->addSource(QStringLiteral("octomx://crash"), sc, QStringLiteral("30.0.0.3:4700"))};
        plugins << p;
    }
    for (NetworkPlugin *p : std::as_const(plugins)) p->start();
    if (torrent) {
        node = std::make_unique<BtNode>(root + QStringLiteral("/nodeB"), true);
        if (!node->start()) {
            say(QStringLiteral("ERROR libtorrent did not start"));
            return 3;
        }
        node->ctl->setRateLimits(store == QLatin1String("merged") ? rate / 2 : rate, 0);
        req = DownloadRequest();
        req.uri = cl.value(QStringLiteral("torrent"));
        if (store == QLatin1String("merged")) {   // a torrent + an HTTP mirror: pieces injected from the mirror
            auto *http = new TestPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
            SourceConfig m = sc;
            m.bytesPerSec = rate / 2;
            m.chunk = qBound(16 * 1024, m.bytesPerSec / 25, 1 << 20);
            req.sources = {http->addSource(QStringLiteral("https://mirror.example/payload.bin"), m)};
            http->start();
            plugins << http;
        }
    }

    EngineContext ctx;
    ctx.settings = &settings;
    ctx.db = &db;
    ctx.uploads = &uploads;
    ctx.plugins = plugins;
    if (node) {
        ctx.torrents = node->be;
        ctx.torrentPlugin = node->plugin.get();
        ctx.plugins << node->plugin.get();
    }
    ctx.profileDir = root;
    auto engine = std::make_unique<DownloadEngine>(ctx);
    engine->setTuning(fastTuning());
    engine->start();

    QString id;
    const QList<TransferInfo> have = engine->downloads();
    if (!have.isEmpty()) id = have.first().id;
    else id = engine->download(req);
    if (id.isEmpty()) {
        say(QStringLiteral("ERROR the download did not start"));
        return 3;
    }
    say(QStringLiteral("READY"));
    // [crashlie-618] r2: MX_CRASH_CLEAR_AT_START=1: "Clear completed" right after the start (a row that waits for its check
    // is not complete yet: it stays); the row gone is an ERROR line
    if (qEnvironmentVariableIntValue("MX_CRASH_CLEAR_AT_START") > 0) engine->clearCompleted();

    QElapsedTimer clock;
    clock.start();
    bool quitting = false;
    int exitCode = 0;
    auto quitNow = [&](const QString &why, int code) {
        if (quitting) return;
        quitting = true;
        exitCode = code;
        QElapsedTimer t;
        t.start();
        engine->shutdown();
        engine.reset();
        if (node) node->plugin->stop();
        db.close();
        durable::saveJournal(journalFile);
        say(QStringLiteral("QUIT %1 %2").arg(t.elapsed()).arg(why));
        QTimer::singleShot(0, &app, [&] { app.exit(exitCode); });
    };
    QuitSignals *sig = nullptr;
    if (!qEnvironmentVariableIsSet("MX_CRASH_NO_SIGNALS")) {
        sig = QuitSignals::install(&app);
        QObject::connect(sig, &QuitSignals::requested, &app, [&](const QString &why) {
            quitNow(why, 4);
            if (sig) sig->finished();
        });
    }

    // [crashlie-618] the power cut (+ SIGKILL) of --stop cut, also at the end of a download: --stop cutdone cuts --after
    // ms after the row first shows all its bytes (before or after it says Complete), --stop cutcomplete when the row
    // says Complete (instead of DONE); neither ever ends with DONE: the next start must check what this run wrote
    const auto cutNow = [&] {
        QString rep;
        const qint64 n = durable::simulatePowerCut(&rep);
        // [crashlie-618] MX_CRASH_ZERO_BTRECORD=1: the cut also takes the BitTorrent records (<nodeB>/bt/torrents/*.json)
        // as a record rewritten in place and unsynced in this run would be lost: every byte zero, the size kept
        if (node && qEnvironmentVariableIntValue("MX_CRASH_ZERO_BTRECORD") > 0) {
            int z = 0;
            const QFileInfoList recs = QDir(root + QStringLiteral("/nodeB/bt/torrents")).entryInfoList({QStringLiteral("*.json")}, QDir::Files);
            for (const QFileInfo &fi : recs) {
                QFile f(fi.absoluteFilePath());
                if (!f.open(QIODevice::ReadWrite)) continue;
                f.write(QByteArray(int(f.size()), '\0'));
                f.flush();
                durable::syncFile(f);
                ++z;
            }
            rep += QStringLiteral(", %1 BitTorrent records zeroed").arg(z);
        }
        QFile::remove(journalFile);
        say(QStringLiteral("CUT %1 %2").arg(n).arg(rep.left(300)));
#ifdef Q_OS_WIN
        TerminateProcess(GetCurrentProcess(), 9);
#else
        std::raise(SIGKILL);
#endif
    };
    const bool cutAtEnd = stop == QLatin1String("cutdone") || stop == QLatin1String("cutcomplete");
    bool allSeen = false;
    qint64 allAtMs = -1;   // [crashlie-618] r2m
    qint64 redoUntil = 0;  // [btaway-618] round 8c
    // [crashlie-618] r2m: "BUSY 1" when the engine keeps the row's file from the library (Download::busyPaths), else 0
    const auto busyNow = [&](const TransferInfo &t) {
        engine::Download *dl = engine ? engine->downloadObject(id) : nullptr;
        if (!dl || t.savePath.isEmpty()) return -1;
        for (const QString &p : dl->busyPaths())
            if (QDir::cleanPath(p) == QDir::cleanPath(t.savePath)) return 1;
        return 0;
    };
    // [crashlie-618] r2m: MX_CRASH_QUIT_IN_CHECK=1: the safe quit as soon as the row's check runs ("INCHECK")
    QTimer inCheck;
    if (qEnvironmentVariableIntValue("MX_CRASH_QUIT_IN_CHECK") > 0) {
        inCheck.setInterval(2);
        QObject::connect(&inCheck, &QTimer::timeout, &app, [&] {
            engine::Download *dl = engine && !quitting ? engine->downloadObject(id) : nullptr;
            if (!dl || !dl->isVerifying()) return;
            inCheck.stop();
            say(QStringLiteral("INCHECK %1").arg(engine->transfer(id).statusText));
            quitNow(QStringLiteral("in check"), 6);
        });
        inCheck.start();
    }
    bool peerAdded = false;
    QTimer poll;
    poll.setInterval(100);
    qint64 lastPrint = -1000;
    QObject::connect(&poll, &QTimer::timeout, &app, [&] {
        if (quitting) return;
        if (node && !peerAdded && !engine->debugInfo(id).value(QStringLiteral("torrentId")).toString().isEmpty()) {
            const QString tid = engine->debugInfo(id).value(QStringLiteral("torrentId")).toString();
            if (node->be->torrents().contains(tid)) {
                node->ctl->addPeer(tid, cl.value(QStringLiteral("peer")));
                peerAdded = true;
            }
        }
        const TransferInfo t = engine->transfer(id);
        if (t.id.isEmpty()) {   // [crashlie-618] r2
            poll.stop();
            say(QStringLiteral("ERROR the row is gone"));
            quitNow(QStringLiteral("error"), 5);
            return;
        }
        if (clock.elapsed() - lastPrint >= 250) {
            lastPrint = clock.elapsed();
            say(QStringLiteral("P %1 %2 %3 %4").arg(t.done).arg(t.size).arg(int(t.state)).arg(t.statusText));
        }
        if (stop == QLatin1String("cuthalf") && t.size > 0 && t.done * 2 >= t.size && !allSeen) {   // [crashlie-618] in the middle
            allSeen = true;
            say(QStringLiteral("HALF %1 %2 %3").arg(t.done).arg(int(t.state)).arg(t.statusText));
            QTimer::singleShot(qMax(0, after), &app, cutNow);
        }
        if (cutAtEnd && !allSeen && t.size > 0 && t.done >= t.size) {   // [crashlie-618]
            allSeen = true;
            say(QStringLiteral("ALL %1 %2 %3").arg(t.done).arg(int(t.state)).arg(t.statusText));
            allAtMs = clock.elapsed();
            if (stop == QLatin1String("cutdone")) QTimer::singleShot(qMax(0, after), &app, cutNow);
        }
        if (cutAtEnd && (t.state == TransferState::Completed || t.state == TransferState::Seeding)) {   // [crashlie-618]
            poll.stop();
            if (allAtMs >= 0) say(QStringLiteral("GAP %1").arg(clock.elapsed() - allAtMs));   // [crashlie-618] r2m: all bytes in .. Complete
            say(QStringLiteral("COMPLETE %1 %2").arg(int(t.state)).arg(t.statusText));
            cutNow();
        }
        if (t.state == TransferState::Completed || t.state == TransferState::Seeding) {
            poll.stop();
            // [crashlie-618] the backend's own word on its torrent: paused (1) or running (0); -1 without one
            const QString tid = engine->debugInfo(id).value(QStringLiteral("torrentId")).toString();
            const int btPaused = node && !tid.isEmpty() && node->be->torrents().contains(tid) ? int(node->be->snapshot(tid).paused) : -1;
            say(QStringLiteral("BUSY %1").arg(busyNow(t)));   // [crashlie-618] r2m
            say(QStringLiteral("STATUS %1 %2 %3 %4").arg(int(t.state)).arg(btPaused).arg(t.sharing).arg(t.statusText));
            say(QStringLiteral("DONE %1 %2").arg(QString::fromLatin1(sha1OfFile(t.savePath).toHex()), t.savePath));
            // [crashlie-618] r2: MX_CRASH_KILL_AFTER_DONE_MS=<ms>: a kill that long after DONE (a stop without the close, no
            // power cut: what was synced stays)
            // [crashlie-618] r2n: MX_CRASH_SEED_TOGGLE=1: the user's Pause, then Resume, of the row ("TOGGLED <sharing before>")
            if (qEnvironmentVariableIntValue("MX_CRASH_SEED_TOGGLE") > 0) {
                engine->pause(id);
                engine->resume(id);
                say(QStringLiteral("TOGGLED %1").arg(t.sharing));
            }
            // [btaway-618] round 8d: MX_CRASH_RUN_AT_DONE=1: the backend asked to run the torrent at DONE, past the engine's
            // refusals (its row's resume, the user's resume of its seeding): "RAN"
            if (qEnvironmentVariableIntValue("MX_CRASH_RUN_AT_DONE") > 0 && node && !tid.isEmpty()) {
                node->be->resumeTorrent(tid);
                node->be->setSeedingPaused(tid, false);
                say(QStringLiteral("RAN"));
            }
            // [btaway-618] round 8c: MX_CRASH_RESTART_AT_DONE=1: the user's Restart Download at DONE ("RESTART <offered> <why>"),
            // then "REDONE <sha1> <path>" when the row is complete again (or "REDONE none" after 90 s), and the proper quit
            if (qEnvironmentVariableIntValue("MX_CRASH_RESTART_AT_DONE") > 0) {
                QString why;
                const bool can = engine->canRestartDownload(id, &why);
                say(QStringLiteral("RESTART %1 %2").arg(int(can)).arg(why));
                if (!can || !engine->restartDownload(id)) {
                    QTimer::singleShot(3000, &app, [&] { quitNow(QStringLiteral("done"), 0); });
                    return;
                }
                auto *redo = new QTimer(&app);
                redo->setInterval(250);
                QObject::connect(redo, &QTimer::timeout, &app, [&, redo] {
                    const TransferInfo x = engine->transfer(id);
                    const bool doneAgain = (x.state == TransferState::Completed || x.state == TransferState::Seeding) && !x.savePath.isEmpty();
                    if (!doneAgain && clock.elapsed() < redoUntil) return;
                    redo->stop();
                    say(doneAgain ? QStringLiteral("REDONE %1 %2").arg(QString::fromLatin1(sha1OfFile(x.savePath).toHex()), x.savePath) : QStringLiteral("REDONE none"));
                    quitNow(QStringLiteral("done"), 0);
                });
                redoUntil = clock.elapsed() + 90000;
                QTimer::singleShot(1500, &app, [redo] { redo->start(); });   // (after the row left Completed)
                return;
            }
            if (const int ms = qEnvironmentVariableIntValue("MX_CRASH_KILL_AFTER_DONE_MS"); ms > 0) {
                QTimer::singleShot(ms, &app, [&, tid] {
                    // [crashrev2-618] review: what the row and its torrent are that long after DONE; [crashlie-618] r2m: BUSY
                    TransferInfo late;
                    for (const TransferInfo &x : engine->downloads())
                        if (x.id == id) late = x;
                    const int p2 = node && !tid.isEmpty() && node->be->torrents().contains(tid) ? int(node->be->snapshot(tid).paused) : -1;
                    // what of it may be named to other parties, and what the read of its finished file proved, kinds counted
                    const QVariantMap dbg = engine->debugInfo(id);
                    const auto kinds = [](const QVariant &v) {
                        int n = 0;
                        const QVariantMap m = v.toMap();
                        for (auto it = m.constBegin(); it != m.constEnd(); ++it)
                            n += it.key() != QLatin1String("btFileIndex") && !it.value().toString().isEmpty();
                        return n;
                    };
                    say(QStringLiteral("NAMED %1 %2").arg(kinds(dbg.value(QStringLiteral("forOthers")))).arg(kinds(dbg.value(QStringLiteral("proven")))));
                    say(QStringLiteral("LATE %1 %2 %3 %4 %5").arg(int(late.state)).arg(p2).arg(late.sharing).arg(busyNow(late)).arg(late.statusText));
                    say(QStringLiteral("KILLED"));
#ifdef Q_OS_WIN
                    TerminateProcess(GetCurrentProcess(), 9);
#else
                    std::raise(SIGKILL);
#endif
                });
                return;
            }
            quitNow(QStringLiteral("done"), 0);
        } else if (t.state == TransferState::Error) {
            poll.stop();
            say(QStringLiteral("ERROR %1").arg(t.statusText));
            quitNow(QStringLiteral("error"), 5);
        }
    });
    poll.start();

    if (stop == QLatin1String("quit") && after > 0) {
        QTimer::singleShot(after, &app, [&] { quitNow(QStringLiteral("timer"), 3); });
    } else if (stop == QLatin1String("closenow") && after > 0) {   // the safe quit, "Close now" pressed 200 ms later
        QTimer::singleShot(after, &app, [&] {
            engine->beginShutdown();
            QTimer::singleShot(200, &app, [&] {
                say(QStringLiteral("CLOSENOW %1 bytes not saved").arg(engine->unsavedBytes()));
                engine->closeNow();
                quitNow(QStringLiteral("close now"), 3);
            });
        });
    } else if (stop == QLatin1String("cut") && after > 0) {
        QTimer::singleShot(after, &app, cutNow);
    }
    const int rc = app.exec();
    for (NetworkPlugin *p : std::as_const(plugins)) delete p;
    return rc;
}
