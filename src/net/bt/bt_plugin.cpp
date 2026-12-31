// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: BitTorrent plugin facade (main thread side).
#include "bt_plugin_impl.h"
#include "mx/seed_limit.h"
#include "bt_rename.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QHash>
#include <QtCore/QScopeGuard>
#include <QtCore/QThread>

#include <algorithm>
#include <tuple>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <functional>

#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/hasher.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/write_resume_data.hpp>   // [seedcopy-618] write_torrent_file_buf

#include "mx/background.h"
#include "mx/log_text.h"
#include "mx/net_policy.h"
#include "mx/settings_keys.h"
#include "mx/ui_text.h"

namespace mx {

NetworkPlugin *createBitTorrentPlugin(QObject *parent)
{
    return new bt::BtPlugin(parent);
}

namespace bt {
namespace {
std::atomic<int> g_listsWaiting{0};   // [i77-618] btListsWaitingForTests (counted in every build: one add)
} // namespace
} // namespace bt

int btListsWaitingForTests() { return bt::g_listsWaiting.load(); }

namespace bt {

namespace {
constexpr qint64 kMaxTorrentFile = 32 * 1024 * 1024;

#ifdef MX_TEST_HOOKS
std::atomic<int> g_slowPathUs{0};          // [i77-618] setSlowPathsForTests
std::atomic<int> g_pathAsksOnMain{0};
#endif

QString canonicalPath(const QString &path)
{
#ifdef MX_TEST_HOOKS
    if (const int us = g_slowPathUs.load(); us > 0)
        QThread::usleep(static_cast<unsigned long>(us));
    if (QCoreApplication::instance() && QThread::currentThread() == QCoreApplication::instance()->thread())
        ++g_pathAsksOnMain;
#endif
    const QFileInfo fi(path);
    const QString c = fi.canonicalFilePath();
    return c.isEmpty() ? QDir::cleanPath(fi.absoluteFilePath()) : c;
}
} // namespace

#ifdef MX_TEST_HOOKS
void BtPlugin::setSlowPathsForTests(int us) { g_slowPathUs = us; }
int BtPlugin::pathAsksOnMainForTests() { return g_pathAsksOnMain.load(); }
#endif

BtPlugin::BtPlugin(QObject *parent) : NetworkPlugin(parent)
{
    m_events = new BitTorrentEvents(this);
    m_status.net = Net::BitTorrent;
    m_status.state = ConnState::Disconnected;
    m_status.statusText = MX_TT("Offline");
    m_clock.start();
    m_startedEpochMs = QDateTime::currentMSecsSinceEpoch();   // [pub-618] review 4
    m_hashPool.setMaxThreadCount(1);
    m_libraryPool.setMaxThreadCount(1);
    m_pathPool.setMaxThreadCount(1);   // [i77-618]
    m_privatePool.setMaxThreadCount(1);   // [i77-618] the notes of private torrents, in their order
    m_changedTimer.setInterval(250);
    connect(&m_changedTimer, &QTimer::timeout, this, &BtPlugin::flushChanged);
    m_cfgTimer.setSingleShot(true);
    m_cfgTimer.setInterval(300);
    connect(&m_cfgTimer, &QTimer::timeout, this, &BtPlugin::reloadConfig);
    m_rateTimer.setInterval(200);   // [bw-2] the budget moves every 100 ms (was polled once a second)
    connect(&m_rateTimer, &QTimer::timeout, this, &BtPlugin::pollRates);
    m_orphanTimer.setInterval(1000);   // [ask-612] names held while no download holds them
    connect(&m_orphanTimer, &QTimer::timeout, this, &BtPlugin::checkOrphans);
}

BtPlugin::~BtPlugin()
{
    if (m_listWaits)
        --g_listsWaiting;   // [i77-618]
    delete m_hidden;   // [i2p-1] while the rest is still there
    m_cancelHashing->store(true);
    m_cancelPaths->store(true);
    if (m_gate)
        m_gate->cancel(*m_gateJob);
    m_hashPool.waitForDone();
    m_libraryPool.waitForDone();
    m_pathPool.waitForDone();   // [i77-618] at most the question to the disk it asks now
    m_privatePool.waitForDone();   // [i77-618] a write of the notes that runs
    // [i77c-618] and what waits for the notes (after a stopSoon(): the removals, then its own steps), in its order,
    // before the end (the program ends: a bounded wait is right here)
    if (m_worker && (m_privateDirty || !m_afterPrivateSave.isEmpty() || m_privateWriting))
        flushPrivateOriginsNow();
    if (m_worker) {
        Worker *w = m_worker;
        m_worker = nullptr;
        const int endMs = m_sessionEndMs;
        QMetaObject::invokeMethod(w, [w, endMs] {
            w->teardown(3000, endMs);
            delete w;
        }, Qt::BlockingQueuedConnection);
    }
    if (m_thread) {
        m_thread->quit();
        m_thread->wait();
        delete m_thread;
    }
    endLimiterReports();   // [limit-617] r2 it goes away
}

// [limit-617] r2 the shared upload limit holds BitTorrent's last report of its uploads until the next one, however late
// it comes (a loaded machine): it is told when there will be none (stopped, rates set by hand, gone), so that it never
// has to guess from a timer. The I2P session never reports by itself (its peers are in this side's reports)
void BtPlugin::endLimiterReports()
{
    if (!m_ctx.limiter || m_isHidden || std::exchange(m_reportsEnded, true)) return;
    m_ctx.limiter->reportEnd(RateLimiter::Up, Net::BitTorrent);
}

template <typename F> void BtPlugin::toWorkerBlocking(F &&fn)
{
    if (m_worker)
        QMetaObject::invokeMethod(m_worker, std::forward<F>(fn), Qt::BlockingQueuedConnection);
}

// [readd-617] r3 tests (MX_TEST_HOOKS; else nothing is sent)
bool BtPlugin::handleGoneForTests(const QString &id)
{
    bool gone = false;
#ifdef MX_TEST_HOOKS
    if (Worker *w = m_worker)
        toWorkerBlocking([w, id, &gone] { gone = w->handleGoneForTests(id); });
#else
    Q_UNUSED(id)
#endif
    return gone;
}

int BtPlugin::watchedForTests(const QString &id)
{
    int n = -1;
#ifdef MX_TEST_HOOKS
    if (Worker *w = m_worker)
        toWorkerBlocking([w, id, &n] { n = w->watchedForTests(id); });
#else
    Q_UNUSED(id)
#endif
    return n;
}

void BtPlugin::commandsForTests(const QString &id, bool asNotRemoving)
{
#ifdef MX_TEST_HOOKS
    Worker *w = m_worker;
    if (!w)
        return;
    const QString dir = m_dataDir + QStringLiteral("/nowhere");
    // [readd-617] r4: each as the worker runs a command of the facade for the add now (forAdd), in one go (nothing of the
    // worker runs between them)
    std::vector<std::function<void()>> ops;
    ops.push_back([w, id] { w->setI2pAlso(id, false); });
    ops.push_back([w, id] { w->mergeTrackers(id, {}, false); });
    ops.push_back([w, id] { w->requestTrackers(id); });
    ops.push_back([w, id] { w->editTrackers(id, TrackerEdit{}); });
    ops.push_back([w, id] { w->pauseTorrent(id); });
    ops.push_back([w, id] { w->resumeTorrent(id); });
    ops.push_back([w, id] { w->setSeedingPaused(id, true); });
    ops.push_back([w, id] { w->setWantedFiles(id, {0}); });
    ops.push_back([w, id] { w->setPriority(id, 1); });
    ops.push_back([w, id] { w->recheck(id); });
    ops.push_back([w, id] { w->dropFiles(id, {0}); });
    ops.push_back([w, id] { w->dropFilesDone(id, false); });
    ops.push_back([w, id, dir] { w->moveStorage(id, dir); });
    ops.push_back([w, id] { w->cutMoveSettled(id); });
    ops.push_back([w, id] { w->renameFiles(id, {}, true); });
    ops.push_back([w, id] { w->followSeed(id, QString()); });
    ops.push_back([w, id] { w->decideNames(id, {}, QString()); });
    ops.push_back([w, id] { w->reannounce(id); });
    ops.push_back([w, id] { w->announceNow(id); });
    ops.push_back([w, id] { w->reserve(id, {0}, true); });
    ops.push_back([w, id] { w->setOrder(id, true, true); });
    ops.push_back([w, id] { w->setStream(id, {{0, 1000}}, false, 0); });
    ops.push_back([w, id] { w->confirmOnDisk(id, {0}); });
    ops.push_back([w, id] { w->flush(id); });
    ops.push_back([w, id] { w->inject(id, 0, QByteArray(16, 'x')); });
    ops.push_back([w, id] { w->addPeer(id, QStringLiteral("127.0.0.1:9")); });
    toWorker([w, id, ops, asNotRemoving] { w->runForTests(id, ops, asNotRemoving); });
    toWorker([w, id] { w->keepWithoutRow(id); });
    toWorker([w, id] { w->takeRowBack(id); });
    toWorker([w, id] { w->wantLeftWord(id); });
    toWorker([w, id] { w->endUploads(id, TypedText()); });
    toWorker([w] { w->everyTorrentForTests(); });
#else
    Q_UNUSED(id)
    Q_UNUSED(asNotRemoving)
#endif
}

bool BtPlugin::askWorkerForTests(const std::function<bool(Worker *)> &ask)
{
    bool yes = false;
#ifdef MX_TEST_HOOKS
    if (Worker *w = m_worker)
        toWorkerBlocking([w, &yes, &ask] { yes = ask(w); });
#else
    Q_UNUSED(ask)
#endif
    return yes;
}

// ------------------------------------------------------------------------------------------------ lifecycle
void BtPlugin::init(const PluginContext &ctx)
{
    if (m_inited)
        return;
    m_ctx = ctx;
    m_gate = ctx.library ? ctx.library->hashGate() : nullptr;   // [lt-1]
    m_dataDir = !ctx.dataDir.isEmpty() ? ctx.dataDir : ctx.profileDir + QStringLiteral("/bt");
    QDir().mkpath(m_dataDir);
    m_cfg = Config::fromSettings(ctx.settings);
    applyCtxToConfig();
    const QString ca = setupCaBundle();
    qCInfo(lcBt) << "HTTPS tracker CA source:" << (ca.isEmpty() ? QStringLiteral("(none found)") : userText(ca));
    loadNodes();

    m_thread = new QThread;
    m_thread->setObjectName(QStringLiteral("mx.bt.session"));
    m_worker = new Worker(this, this, m_dataDir);
    m_book = std::make_shared<Worker::OriginBook>();   // [i77-618] fileOrigins without a question to the worker
    m_worker->setOriginBook(m_book);
    m_worker->setProfileClock(ctx.profileClock);   // [audit-611]
    m_worker->setHashGate(m_gate);   // [btaway-618] round 8: the proof of a held torrent's files reads in its turn
    m_worker->setHeldKnown(ctx.library != nullptr);   // [mine-614b] from the start, before its first list
    m_worker->setStreamCacheDir(m_streamDir);   // [ghost-618] told before init(): a stream's torrent is restricted in its add
    m_worker->setExpectRows(m_expectRows, m_isHidden ? QStringLiteral("BitTorrent over I2P") : QStringLiteral("BitTorrent"));   // [ghost-618]
    if (m_rowsTold)   // [ghost-618] r2 a session made in the middle of a run (makeHiddenSide): the last tell, before its records
        m_worker->setRowsAtStart(m_lastRowIds);
    m_worker->moveToThread(m_thread);
    m_thread->start();
    Worker *w = m_worker;
    const Config cfg = m_cfg;
    const QStringList nodes = m_userNodes, trackers = m_userTrackers;
    m_inited = true;
    if (ctx.i2p)   // [i2p-1]
        connect(ctx.i2p, &I2p::changed, this, [this] {
            if (m_isHidden || !m_also.isEmpty())
                m_cfgTimer.start();
            if (m_isHidden)
                for (auto it = m_snap.begin(); it != m_snap.end(); ++it) {
                    showI2pWait(*it);
                    noteChanged(it.key());
                }
        });
    toWorkerBlocking([w, cfg, nodes, trackers] { w->init(cfg, nodes, trackers); });
    // deliver the restored torrents now, so torrents()/snapshot() are valid when init() returns
    m_restoring = true;
    QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);
    m_restoring = false;

    if (ctx.settings) {
        connect(ctx.settings, &Settings::changed, this, [this](const QString &key, const QVariant &) {
            if (key.startsWith(QLatin1String("bt/")) || key.startsWith(QLatin1String("connection/"))
                || key.startsWith(QLatin1String("bandwidth/")))
                m_cfgTimer.start();
            if (key == keys::bt::SeedLibrary && m_haveShared)   // [net-3] on: seed them; off: stop at once
                QTimer::singleShot(0, this, [this] { setSharedFiles(m_lastShared); });
        });
    }
    m_changedTimer.start();
    m_rateTimer.start();
    pollRates();
    if (!QDir(Worker::torrentsDir(m_dataDir + QStringLiteral("/i2p"))).isEmpty())   // [i2p-1]
        makeHiddenSide();
}

void BtPlugin::start()
{
    if (!m_inited || m_started)
        return;
    m_started = true;
    m_cfg = Config::fromSettings(m_ctx.settings);
    applyCtxToConfig();
    Worker *w = m_worker;
    const Config cfg = m_cfg;
    toWorker([w, cfg] { w->goOnline(cfg); });
    m_status.state = ConnState::Connecting;
    m_status.statusText = MX_TT("Starting...");
    emit statusChanged(m_status);
    if (m_hidden)
        m_hidden->start();
}

void BtPlugin::stop()
{
    if (m_hidden)
        m_hidden->stop();
    if (!m_started)
        return;
    flushPrivateOriginsNow();   // [seed-611] the notes and the removals that wait for them, before the session stops
    failAllProbes(MX_TR("BitTorrent was stopped."));   // [parent-files]
    m_started = false;
    Worker *w = m_worker;
    // [limit-617] r3 its reports end here (wFlows() takes none from now on), not after goOffline() below: that saves
    // the resume data of every torrent (up to 2 minutes; 3 s after "Close now") while libtorrent is paused, and its part
    // of the upload limit was held for nobody all that time. Its last bytes, posted meanwhile, are still counted.
    // [limit-617] r4 libtorrent pauses first (a short wait for its thread): told before, it sent outside the limit
    // until the worker got to its pause
    toWorkerBlocking([w] { w->pauseNow(); });
    endLimiterReports();
    // [safe-1] every torrent's resume data, as long as it takes (a last resort of 2 minutes for a
    // hung disk); 3 s after "Close now"
    const int wait = m_quitHurry ? 3000 : 120000;
#ifdef MX_TEST_HOOKS
    toWorkerBlocking([w, wait, hold = m_stopHoldMsForTests] {
        if (hold > 0) QThread::msleep(hold);   // [limit-617] r3 tests: a goOffline() that takes long
        w->goOffline(wait);
    });
#else
    toWorkerBlocking([w, wait] { w->goOffline(wait); });
#endif
    QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);
    m_map = NetworkMap();   // [maps-1]
    m_mapCounters.clear();   // [maps-618] L3
}

// [i77-618] stop() during the session: the same steps, posted to the worker in their order (a start() after it posts its
// own after them); the window's thread waits for none of them. [i77c-618] Nor for the notes of private torrents: their
// write (started now if they wait) runs on its thread, and the removals that wait for it, then these steps, follow it
// in their order (toWorker)
void BtPlugin::stopSoon()
{
    if (m_hidden)
        m_hidden->stopSoon();
    if (!m_started)
        return;
    if (m_privateDirty || !m_afterPrivateSave.isEmpty())
        flushPrivateOrigins();
    failAllProbes(MX_TR("BitTorrent was stopped."));   // [parent-files]
    m_started = false;
    Worker *w = m_worker;
    toWorker([w] { w->pauseNow(); });
    endLimiterReports();
    const int wait = m_quitHurry ? 3000 : 120000;
    toWorker([w, wait] { w->goOffline(wait); });
    m_map = NetworkMap();   // [maps-1]
    m_mapCounters.clear();   // [maps-618] L3
}

#ifdef MX_TEST_HOOKS
void BtPlugin::hangWorkerForTests(int ms)   // [limit-617] r4
{
    toWorker([ms] { QThread::msleep(ms); });
}
#endif

void BtPlugin::prepareStop(bool closeNow)
{
    if (m_hidden) m_hidden->prepareStop(closeNow);
    if (closeNow) m_quitHurry = true;
    if (closeNow && m_worker) m_worker->hurry(3000);   // [i77c-618] also a goOffline() a stopSoon() posted before
    if (!m_started || m_quitPrepared || closeNow) return;
    m_quitPrepared = true;
    Worker *w = m_worker;
    if (w) w->armQuitSaving();
    toWorker([w] { w->beginOffline(); });
}

// [iss-11] estimates: a connected peer with its buffers in libtorrent ~40 KB, a torrent's record and
// state ~8 KB plus its piece hashes (20 bytes a piece)
QList<MemoryUse> BtPlugin::memoryUse() const
{
    qint64 torrents = 0, peers = 0, pieces = 0, seeds = 0;
    for (const BtPlugin *side : {static_cast<const BtPlugin *>(this), static_cast<const BtPlugin *>(m_hidden)}) {
        if (!side) continue;
        torrents += side->m_snap.size();
        seeds += side->m_seedTi.size();
        for (const TorrentSnapshot &t : side->m_snap) {
            peers += t.seeds + t.peers;
            pieces += t.numPieces;
        }
    }
    return {{QStringLiteral("BitTorrent torrents"), torrents, torrents * 8192 + pieces * 20},
            {QStringLiteral("BitTorrent library seeds"), seeds, 0},
            {QStringLiteral("BitTorrent peers"), peers, peers * 40 * 1024}};
}

bool BtPlugin::savePending() const
{
    return (m_hidden && m_hidden->savePending()) || (m_worker && m_quitPrepared && m_worker->quitSaving());
}

void BtPlugin::applyCtxToConfig()
{
    if (!m_ctx.clientName.isEmpty())
        m_cfg.clientName = m_ctx.clientName;
    if (!m_ctx.clientVersion.isEmpty())
        m_cfg.clientVersion = m_ctx.clientVersion;
    m_cfg.coreMapsPorts = m_ctx.coreMapsPorts;
    m_cfg.announcePort = m_announcePort;
    applyI2pConfig();   // [i2p-1]
}

// [diag-1] the core's port mapper forwarded (or lost) one of our ports: trackers and the DHT must
// get the external port when the router gave a different one
void BtPlugin::portMappingChanged(const PortMapping &m)
{
    if (m.proto != QLatin1String("TCP")) return;
    const int want = (m.result == PortMapping::Mapped && m.externalPort > 0 && m.externalPort != m.internalPort) ? m.externalPort : 0;
    if (want == m_announcePort) return;
    m_announcePort = want;
    qCInfo(lcBt) << "announcing port" << (want ? want : m.internalPort) << "(router mapping: internal" << m.internalPort
                 << "external" << m.externalPort << ")";
    if (m_inited) reloadConfig();
}

void BtPlugin::recheckConnectivity()
{
    for (const QString &id : m_order) reannounce(id);
}

void BtPlugin::wDiag(const QHash<QString, TorrentDiag> &torrents, const PluginDiagnostics &session)
{
    m_torrentDiag = torrents;
    m_sessionDiag = session;
    if (!m_started) m_sessionDiag.bindings.clear();
}

void BtPlugin::reloadConfig()
{
    const QStringList oldNodes = m_cfg.bootstrapNodes;
    m_cfg = Config::fromSettings(m_ctx.settings);
    applyCtxToConfig();
    Worker *w = m_worker;
    const Config cfg = m_cfg;
    toWorker([w, cfg] { w->applyConfig(cfg); });
    if (oldNodes != m_cfg.bootstrapNodes)
        emit serversChanged();
    pollRates();
}

void BtPlugin::pollRates()
{
    if (m_manualRates || !m_inited)
        return;
    int d = 0, u = 0;
    if (m_ctx.limiter) {
        d = m_ctx.limiter->budgetBps(RateLimiter::Down, Net::BitTorrent);
        u = m_ctx.limiter->budgetBps(RateLimiter::Up, Net::BitTorrent);
    }   // without a limiter (tests, tools): unlimited unless setRateLimits() is used
    if (m_isHidden)   // [i2p-1] the other side divides the budget
        return;
    if (m_hidden) {
        m_hidden->setRateLimits(splitBudget(d, 0), splitBudget(u, 1));
        d = d > 0 ? qMax(1024, d - m_hidden->m_appliedDown) : 0;
        u = u > 0 ? qMax(1024, u - m_hidden->m_appliedUp) : 0;
    }
    // [limit-617] r4 its worker does not answer (no report for kWorkerLostMs while they run): the limiter frees
    // BitTorrent's part then (its watchdog), and the budgets posted to the worker wait in its queue while libtorrent's
    // own threads go on sending what they were last handed (at 480 KiB/s with 8 peers beside one eD2k upload, a hang of
    // 60 s let through 19,613 KiB beyond the limit, about 1.9 times the limit for 50 s, never paid back). libtorrent's
    // upload limit is set from here, without the worker: a twentieth of the limit (the lowest budget the limiter hands
    // BitTorrent), so the part the others took is not spent twice; its peers keep a trickle. The worker's next
    // report ends it (wFlows()), its next budget is applied again
    if (m_ctx.limiter && m_worker && m_started && !m_reportsEnded && !m_uploadHeld && m_flowsClock.isValid()
        && m_flowsClock.elapsed() > kWorkerLostMs) {
        const int limit = m_ctx.limiter->limitBps(RateLimiter::Up);
        if (limit > 0) {
            m_uploadHeld = true;
            const int held = qMax(1024, limit / 20);
            m_worker->setUploadFromMainThread(held);
            qCWarning(lcBt).noquote() << QStringLiteral("BitTorrent's worker sent no report for %1 s: libtorrent's uploads are held at %2 KiB/s until it answers")
                                             .arg(QString::number(m_flowsClock.elapsed() / 1000), QString::number(held / 1024));
        }
    }
    if (d == m_appliedDown && u == m_appliedUp)
        return;
    m_appliedDown = d;
    m_appliedUp = u;
    Worker *w = m_worker;
    toWorker([w, d, u] { w->setRateLimits(d, u); });
}

// [i2p-1] the part of the BitTorrent budget the I2P session gets: what it uses and a bit more, at most
// half while the normal session wants more than its part too
int BtPlugin::splitBudget(int budget, int dir) const
{
    if (budget <= 0)
        return 0;
    auto rate = [dir](const BtPlugin *p) { return dir ? p->m_status.rateUpBps : p->m_status.rateDownBps; };
    const int other = dir ? m_appliedUp : m_appliedDown;
    const bool otherWants = other > 0 && rate(this) > other * 0.9;
    return qBound(budget / 16, int(qMin<qint64>(qint64(rate(m_hidden)) * 5 / 4 + 4096, budget)), otherWants ? budget / 2 : budget * 15 / 16);
}

void BtPlugin::setRateLimits(int downBps, int upBps)
{
    if (!m_manualRates) endLimiterReports();   // [limit-617] r2 it reports no more (wFlows())
    m_manualRates = true;
    downBps = qMax(0, downBps);
    upBps = qMax(0, upBps);
    if (downBps == m_appliedDown && upBps == m_appliedUp)
        return;
    m_appliedDown = downBps;
    m_appliedUp = upBps;
    Worker *w = m_worker;
    toWorker([w, downBps, upBps] { w->setRateLimits(downBps, upBps); });
}

// ------------------------------------------------------------------------------------------------ servers
void BtPlugin::loadNodes()
{
    const QJsonObject o = QJsonDocument::fromJson(readFile(m_dataDir + QStringLiteral("/nodes.json"))).object();
    m_userNodes.clear();
    m_userTrackers.clear();
    for (const QJsonValue &v : o.value(QStringLiteral("nodes")).toArray())
        m_userNodes << v.toString();
    for (const QJsonValue &v : o.value(QStringLiteral("trackers")).toArray())
        m_userTrackers << v.toString();
}

void BtPlugin::saveNodes()
{
    QJsonObject o;
    o.insert(QStringLiteral("nodes"), QJsonArray::fromStringList(m_userNodes));
    o.insert(QStringLiteral("trackers"), QJsonArray::fromStringList(m_userTrackers));
    writeFileAtomic(m_dataDir + QStringLiteral("/nodes.json"), QJsonDocument(o).toJson());
}

QList<ServerEntry> BtPlugin::servers() const
{
    QList<ServerEntry> out;
    const ConnState dhtState = !m_started || !m_cfg.dht ? ConnState::Disconnected
                               : m_status.peers > 0     ? ConnState::Connected
                                                        : ConnState::Connecting;
    auto add = [&](const QString &addr, const TypedText &desc, bool isStatic, ConnState st) {
        ServerEntry e;
        e.net = Net::BitTorrent;
        e.id = addr;
        e.address = addr;
        QString host;
        int port = 0;
        e.name = parseHostPort(addr, &host, &port, 6881) ? host : addr;
        e.state = st;
        e.description = desc;
        e.ownDescription = true;   // [lang-1]
        e.isStatic = isStatic;
        // [core-5] a DHT row counts nodes, not users
        if (st == ConnState::Connected && !addr.contains(QLatin1String("://"))) {
            e.nodes = m_status.peers;
            e.description = MX_TT("%1, %2").arg(desc).arg(typedNoun(m_status.peers, MX_TR("node")));
        }
        out << e;
    };
    for (const QString &n : m_cfg.bootstrapNodes)
        add(n, MX_TT("DHT bootstrap router"), false, dhtState);
    for (const QString &n : m_userNodes)
        add(n, MX_TT("DHT node (user-added)"), true, dhtState);
    for (const QString &t : m_userTrackers)
        add(t, MX_TT("Tracker (added to all public torrents)"), true,
            m_started ? ConnState::Connected : ConnState::Disconnected);
    return out;
}

void BtPlugin::addServer(const QString &address, const QString &name)
{
    Q_UNUSED(name)
    const QString a = address.trimmed();
    if (a.startsWith(QLatin1String("udp://")) || a.startsWith(QLatin1String("http://"))
        || a.startsWith(QLatin1String("https://")) || isWebTorrentTracker(a)) {   // [wt-617] ws://, wss:// (used while WebTorrent is on)
        if (m_userTrackers.contains(a))
            return;
        m_userTrackers << a;
    } else {
        QString host;
        int port = 0;
        if (!parseHostPort(a, &host, &port, 6881))
            return;
        const QString norm = endpointString(host, port);
        if (m_userNodes.contains(norm) || m_cfg.bootstrapNodes.contains(norm))
            return;
        m_userNodes << norm;
        Worker *w = m_worker;
        toWorker([w, host, port] { w->addDhtNode(host, port); });
    }
    saveNodes();
    Worker *w = m_worker;
    const QStringList nodes = m_userNodes, trackers = m_userTrackers;
    toWorker([w, nodes, trackers] { w->setUserNodes(nodes, trackers); });
    emit serversChanged();
}

void BtPlugin::removeServer(const QString &id)
{
    if (m_userNodes.removeAll(id) || m_userTrackers.removeAll(id)) {
        saveNodes();
        Worker *w = m_worker;
        const QStringList nodes = m_userNodes, trackers = m_userTrackers;
        toWorker([w, nodes, trackers] { w->setUserNodes(nodes, trackers); });
        emit serversChanged();
        return;
    }
    if (m_cfg.bootstrapNodes.contains(id) && m_ctx.settings) {
        QStringList l = m_cfg.bootstrapNodes;
        l.removeAll(id);
        m_ctx.settings->setValue(QString(keys::bt::DhtBootstrapNodes), l);
        m_cfg.bootstrapNodes = l;
        emit serversChanged();
    }
}

void BtPlugin::connectServer(const QString &id)
{
    QString host;
    int port = 0;
    if (!parseHostPort(id, &host, &port, 6881))
        return;
    Worker *w = m_worker;
    toWorker([w, host, port] { w->addDhtNode(host, port); });
}

// [pubview] one torrent's state as the snapshot and the diagnostics of the session tell it. kind: BtOwnTorrent (a
// torrent the user added) or BtLibrarySeed (a shared file's own torrent, only OctoMX users know it). A tracker whose
// last announce succeeded is the only reply the diagnostics count: Confirmed by those trackers; else, with the DHT
// running, Sent (libtorrent announces to the DHT, the replies are not counted); else, seeding, InOurList; NotKnown
// only for the user's torrent that is not finished; args: the peers connected now
PublishInfo BtPlugin::torrentInfo(const BtPlugin *side, const QString &id, PublishReason kind) const
{
    const TorrentSnapshot sn = side->m_snap.value(id);
    if (sn.id.isEmpty())
        return PublishInfo::make(Net::BitTorrent, PublishState::NotPossible, PublishReason::BtNotInSession);
    if (sn.seedPaused)
        return PublishInfo::make(Net::BitTorrent, PublishState::NotPossible, PublishReason::BtSeedingPaused);
    if (!sn.notSeeding.isEmpty()) {   // the worker's words (seed limit, Keep seeding off, no longer shared)
        PublishInfo i = PublishInfo::make(Net::BitTorrent, PublishState::NotPossible, PublishReason::BtNotSeeding);
        i.args << sn.notSeeding;
        return i;
    }
    if (sn.paused)
        return PublishInfo::make(Net::BitTorrent, PublishState::NotPossible, PublishReason::BtTorrentPaused);
    const TorrentDiag dg = side->m_torrentDiag.value(id);
    if (dg.valid && dg.paused)
        return PublishInfo::make(Net::BitTorrent, PublishState::NotPossible, PublishReason::BtTorrentPaused);
    if (dg.valid && dg.queued)
        return PublishInfo::make(Net::BitTorrent, PublishState::Waiting, PublishReason::BtQueued);
    int working = 0, contacted = 0;
    for (const TrackerDiag &t : dg.trackers) {
        contacted += t.contacted;
        working += t.working;
    }
    PublishInfo i = PublishInfo::make(Net::BitTorrent, PublishState::NotKnown, kind);
    i.args << (sn.seeds + sn.peers);
    if (sn.files.size() == 1 && sn.uploadedBytes > 0)   // the torrent's count is this file's only for one file
        i.evidence.bytesUploaded = sn.uploadedBytes;
    if (working > 0) {
        i.state = PublishState::Confirmed;
        i.confirmedBy = working;
        i.outOf = contacted;
    } else if (dg.valid && dg.dhtEnabled && dg.dhtNodes > 0
               && (kind != PublishReason::BtLibrarySeed
                   // [pub-618] a library seed is not announced by libtorrent: it is Sent once its own turn on the DHT
                   // came in this run (Worker::libDhtTick), not as soon as the DHT runs (issue 79)
                   || side->m_traces.value(id).libAnnouncedMs >= side->m_startedEpochMs)) {
        i.state = PublishState::Sent;
    } else if (dg.valid && dg.dhtEnabled && dg.dhtNodes <= 0) {
        i.state = PublishState::Waiting;   // the DHT has no nodes yet
        i.reason = PublishReason::BtNoDhtNodes;
        i.args.clear();
    } else if (kind == PublishReason::BtLibrarySeed || sn.finished) {
        // seeded in the session, no announce we know of: whoever has its hash connects ([pubview] part 4: the
        // user's own torrent too, so Shared Files and the Network column of Transfers agree)
        i.state = PublishState::InOurList;
    }
    return i;
}

// [pubview] a shared file is offered on BitTorrent by a torrent of the user's (a finished download, its file in a
// shared folder) or by its own library seed (bt/seedLibrary): the torrent's state; else why not
PublishInfo BtPlugin::publishInfo(const SharedFile &f) const
{
    buildOwnFiles();   // [seed-611] bt_norow.cpp
    // [i77c-618] by the newest list: while one waits for the real paths of its files, a file of it is known by the
    // real path known already or by its own spelling, and one it no longer has is not in it
    QString c = m_canon.value(f.path);
    if (m_listWaits) {
        QString k;
        c = !m_lastSharedSet.contains(f.path) ? QString() : knownCanon(f.path, &k) ? k : QDir::cleanPath(f.path);
    }
    QString own = m_ownFiles.value(QDir::cleanPath(f.path));
    if (own.isEmpty() && !c.isEmpty()) own = m_ownFiles.value(c);
    // [mine-614] a file of such a torrent that is not wanted now but complete in it (every piece that touches it had):
    // the torrent serves its pieces (libtorrent serves what it has, whatever the priority), so the column says the
    // torrent's state, not "seeding of shared files is off". At the size the torrent knows only
    if (own.isEmpty()) {
        for (const QString &k : {QDir::cleanPath(f.path), c})
            if (!k.isEmpty() && m_heldFiles.contains(k) && m_heldSizes.value(k, -1) == f.size) {
                own = m_heldFiles.value(k);
                break;
            }
    }
    if (!own.isEmpty()) {
        const BtPlugin *side = m_hidden && hiddenSide(own) ? m_hidden : this;
        const TorrentSnapshot sn = side->m_snap.value(own);
        // [seed-611] another file of its torrent left the list: the torrent seeds with all of its shared files or not
        if (!sn.unsharedFile.isEmpty() && sn.unsharedFile != c && sn.unsharedFile != QDir::cleanPath(f.path)) {
            // [net-611] G4 that file lies in a folder switched off for BitTorrent
            PublishInfo i = PublishInfo::make(Net::BitTorrent, PublishState::NotPossible,
                                              offByFolder(sn.unsharedFile) ? PublishReason::BtOtherFileFolderOff : PublishReason::BtOtherFileUnshared);
            i.args << QFileInfo(sn.unsharedFile).fileName();
            return i;
        }
        return torrentInfo(side, own, sn.noRow ? PublishReason::BtKeptTorrent : PublishReason::BtOwnTorrent);
    }
    if (c.isEmpty())   // not in the last list the library gave
        return PublishInfo::make(Net::BitTorrent, PublishState::NotKnown);
    if (m_seeds.hasPath(c))
        return torrentInfo(this, m_seeds.idOf(c), PublishReason::BtLibrarySeed);
    if (m_hashing.contains(c))
        return PublishInfo::make(Net::BitTorrent, PublishState::Waiting, PublishReason::BtHashingForTorrent);
    if (m_libraryDupes.contains(c))
        return PublishInfo::make(Net::BitTorrent, PublishState::NotPossible, PublishReason::BtDuplicateOfDownload);
    if (const auto e = m_endedWithRow.constFind(c); e != m_endedWithRow.cend()) {   // [seed-611] step 2
        PublishInfo i = PublishInfo::make(Net::BitTorrent, PublishState::NotPossible, PublishReason::BtEndedWithRow);
        i.args << e->other << e->folderOff;
        return i;
    }
    if (m_listWaits && !m_seedWanted.contains(c))   // [i77c-618] decided when the list is taken
        return PublishInfo::make(Net::BitTorrent, PublishState::NotKnown);
    if (!m_seedWanted.contains(c))
        return PublishInfo::make(Net::BitTorrent, PublishState::Off, PublishReason::BtLibrarySeedingOff);
    return PublishInfo::make(Net::BitTorrent, PublishState::NotKnown);
}

void BtPlugin::setSharedFiles(const QList<SharedFile> &files)
{
    m_lastShared = files;
    ++m_listsCame;   // [onepass-618] r3
    m_listsNumbered = m_listsNumbered || m_listNoNext;
    m_lastSharedNo = !m_listsNumbered ? m_listsCame : m_listNoNext ? std::exchange(m_listNoNext, 0) : m_lastSharedNo;
    m_lastSharedSet.clear();
    for (const SharedFile &f : files)
        if (f.size > 0)
            m_lastSharedSet.insert(f.path);
    loadEndedWithRow();   // [i77c-618] Shared Files reads the explanations before this list is taken
    // [net-611] the torrents "only over I2P" follow the same list and the same folders: a file unshared or switched off
    // stops them too (before 6.11 that session got no list). It never seeds the library: that is the open session's
    if (m_hidden)
        m_hidden->setSharedFiles(files);
    if (!std::exchange(m_listWaits, true))
        ++g_listsWaiting;
    takeLists();   // [i77-618] at once when every path is known (every list after the first, mostly)
    if (m_listWaits)
        unshareAtOnce(files);
}

// [i77-618] what the disk is asked for, off this thread: the paths of the lists that wait that are not known, and the
// shared folders not known. Nothing: the lists are taken now (the offline files first: the list judges by them)
void BtPlugin::takeLists()
{
    if (m_pathsAsked)   // when the answers come
        return;
    QSet<QString> ask;
    QStringList folders;
    QString c;
    if (m_offlineWaits)
        for (const QString &p : std::as_const(m_lastOffline))
            if (!knownCanon(p, &c))
                ask.insert(p);
    if (m_listWaits) {
        for (const SharedFile &f : std::as_const(m_lastShared))
            if (f.size > 0 && !knownCanon(f.path, &c))
                ask.insert(f.path);
        if (m_ctx.library)
            for (const QString &f : m_ctx.library->folderNets().folders())
                if (!m_folderCanon.contains(f))
                    folders << f;
        for (const QString &p : heldPaths())
            if (!knownCanon(p, &c))
                ask.insert(p);
    }
    if (ask.isEmpty() && folders.isEmpty()) {
        if (std::exchange(m_offlineWaits, false))
            applyOffline(m_lastOffline);
        if (std::exchange(m_listWaits, false)) {
            --g_listsWaiting;
            applyList(m_lastShared);
        }
        m_answers.clear();
        return;
    }
    m_pathsAsked = true;
    const QStringList paths(ask.cbegin(), ask.cend());
    auto cancel = m_cancelPaths;
    m_pathPool.start([this, paths, folders, cancel] {
        QHash<QString, QString> got, gotFolders;
        for (const QString &p : paths) {
            if (cancel->load())
                return;
            got.insert(p, canonicalPath(p));
        }
        for (const QString &f : folders) {
            if (cancel->load())
                return;
            gotFolders.insert(f, QFileInfo(f).canonicalFilePath());
        }
        QMetaObject::invokeMethod(this, [this, got, gotFolders] { pathsKnown(got, gotFolders); }, Qt::QueuedConnection);
    });
}

void BtPlugin::pathsKnown(const QHash<QString, QString> &paths, const QHash<QString, QString> &folders)
{
    m_pathsAsked = false;
    m_answers.insert(paths);
    m_folderCanon.insert(folders);
    takeLists();   // a later list may have brought paths not asked for: asked now
}

// [i77-618] never the disk: as the last list taken had it, as an offline file was found, or an answer of m_pathPool
bool BtPlugin::knownCanon(const QString &path, QString *canon) const
{
    for (const QHash<QString, QString> *h : {&m_canon, &m_offlineAs, &m_heldCanon, &m_answers})
        if (const auto it = h->constFind(path); it != h->cend()) {
            *canon = it.value();
            return true;
        }
    return false;
}

QString BtPlugin::canonOrClean(const QString &path) const
{
    QString c;
    return knownCanon(path, &c) ? c : QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

// [mine-614b] the files of its torrents that are out of the list because a download of OctoMX holds them (it may
// write into them): the library says so, at the same moment as the list (both are read on this thread, from one state
// of it). Those are not unshared: the worker does not stop a torrent for them
QStringList BtPlugin::heldPaths() const
{
    QStringList out;
    if (!m_ctx.library)
        return out;
    for (auto it = m_snap.cbegin(); it != m_snap.cend(); ++it) {
        if (!it->seededPath.isEmpty() || !it->hasMetadata)
            continue;
        const QDir dir(it->savePath);
        for (const TorrentFile &tf : it->files) {
            if (tf.size <= 0 || padFile(tf) || (tf.priority <= 0 && tf.done < tf.size))
                continue;
            const QString p = QDir::cleanPath(dir.filePath(QDir::fromNativeSeparators(tf.path)));
            if (m_ctx.library->heldForDownload(p))   // held, and shared by the user's rules
                out << p;
        }
    }
    return out;
}

// [net-3] a library seed whose file is not shared any more (or every one, with bt/seedLibrary off): its peers' rows end
// with the reason, the torrent goes
void BtPlugin::dropSeed(const QString &path, const QString &id, bool seedLibrary)
{
    const TypedText why = seedLibrary ? MX_TT("Stopped: the file is no longer shared")
                                      : MX_TT("Stopped: shared files are not offered on BitTorrent any more");
    //: Uploads: why an upload ended; the user switched this network off for the folder of the file in Shared Files
    const TypedText reason = seedLibrary && offByFolder(path) ? MX_TT("Stopped: its folder is switched off for this network") : why;   // [net-611] G4
    qCInfo(lcBt) << "not seeding" << userText(path) << "any more:" << reason.logged();
    Worker *w = m_worker;
    toWorker([w, id, reason] { w->endUploads(id, reason); });
    removeTorrent(id, false);
}

// [i77-618] a list that waits for the real paths of files not known yet: the files of the last list taken that are
// surely not in it stop being offered now, before the rest is known (an unshared file is never offered on). Surely: not
// listed by a known path nor spelled so, not offline (a library seed waits for those), and no file of its name among
// those not known yet (it may be one of them under another spelling: the full list decides). Nothing new is offered here
void BtPlugin::unshareAtOnce(const QList<SharedFile> &files)
{
    if (!m_haveShared || m_sharedCanon.isEmpty())
        return;
    // [i77c-618] review M1: a file of the list not known yet can be one of ours under another spelling only with its name
    // AND its size (one file, two spellings): a common name (cover.jpg, readme.txt) of another size holds nothing. An
    // offline file (no size here) holds every file of its name
    QSet<QString> listed, unknownAnySize, unknownNames;
    QSet<QPair<QString, qint64>> unknownSized;
    QString c;
    auto take = [&](const QString &p, qint64 size) {
        if (knownCanon(p, &c)) {
            listed.insert(c);
        } else {
            listed.insert(QDir::cleanPath(QFileInfo(p).absoluteFilePath()));
            unknownNames.insert(QFileInfo(p).fileName());
            if (size > 0)
                unknownSized.insert(qMakePair(QFileInfo(p).fileName(), size));
            else
                unknownAnySize.insert(QFileInfo(p).fileName());
        }
    };
    for (const SharedFile &f : files)
        if (f.size > 0)
            take(f.path, f.size);
    for (const QString &p : std::as_const(m_lastOffline))
        take(p, -1);
    QHash<QString, qint64> sizeOf;   // the size each shared file had in the list taken last
    if (!unknownSized.isEmpty())
        for (const SharedFile &f : std::as_const(m_takenShared))
            if (f.size > 0)
                sizeOf.insert(canonOrClean(f.path), f.size);
    QSet<QString> gone, unsure;
    for (const QString &p : std::as_const(m_sharedCanon))
        if (!listed.contains(p)) {
            const QString name = QFileInfo(p).fileName();
            const auto size = sizeOf.constFind(p);   // (none known: by its name)
            const bool held = unknownAnySize.contains(name)
                              || (size != sizeOf.cend() ? unknownSized.contains(qMakePair(name, *size)) : unknownNames.contains(name));
            (held ? unsure : gone).insert(p);
        }
    if (gone.isEmpty() && unsure == m_unsureCanon)
        return;
    // [i77c-618] one with the name of a file of the list not known yet is held: no guess serves it or ends it
    if (!m_unsureCanon.contains(unsure))
        qCInfo(lcBt) << unsure.size() << "shared files left the list under their spelling while a file of the same name in it waits for the disk: their torrents are held until it answers";
    m_unsureCanon = unsure;
    if (gone.isEmpty()) {
        sharingToWorker();
        return;
    }
    qCInfo(lcBt) << gone.size() << "shared files left the list: no longer offered on BitTorrent, the rest of the list waits for the disk";
    m_sharedCanon.subtract(gone);
    m_seedWanted.subtract(gone);
    for (auto it = m_libraryDupes.begin(); it != m_libraryDupes.end();)
        it = gone.contains(it.key()) ? m_libraryDupes.erase(it) : std::next(it);
    const bool seedLibrary = !m_isHidden && m_ctx.settings && m_ctx.settings->value(QString(keys::bt::SeedLibrary)).toBool();
    QList<QPair<QString, QString>> drop;
    m_seeds.forEach([&](const QString &path, const QString &id) {
        if (gone.contains(path) && m_seeds.pathIn(id, m_sharedCanon).isEmpty())   // [seedcopy-618] a copy stays: the list decides
            drop << qMakePair(path, id);
    });
    for (const auto &d : std::as_const(drop)) {
        m_takenOfflineSeeds.remove(d.second);
        dropSeed(d.first, d.second, seedLibrary);
    }
    sharingToWorker();
}

void BtPlugin::sharingToWorker()
{
    Worker *w = m_worker;
    toWorker([w, paths = m_sharedCanon - m_unsureCanon, offlineSeeds = m_takenOfflineSeeds, nets = m_nets, held = m_takenHeld,
              known = m_ctx.library != nullptr, unsure = m_unsureCanon] { w->applySharing(paths, offlineSeeds, nets, held, known, unsure); });
}

void BtPlugin::applyList(const QList<SharedFile> &files)
{
    const QList<SharedFile> previous = m_takenShared;   // [seedkeep-617] (no copy: shared)
    const QHash<QString, QString> previousCanon = m_canon;
    m_takenShared = files;
    m_haveShared = true;
    m_unsureCanon.clear();   // [i77c-618] the list decides now
    const bool seedLibrary = !m_isHidden && m_ctx.settings && m_ctx.settings->value(QString(keys::bt::SeedLibrary)).toBool();
    // [net-611] G4 the library's choices, each folder also as its canonical path: the worker judges canonical paths,
    // and a torrent's files that the library does not list (not shared, or not read yet) too
    m_nets = FolderNets();
    if (m_ctx.library) {
        const FolderNets nets = m_ctx.library->folderNets();
        QHash<QString, QString> folderCanon;   // [i77-618] asked by takeLists()
        for (const QString &f : nets.folders()) {
            m_nets.put(f, nets.choiceOf(f));
            const QString c = folderCanon.insert(f, m_folderCanon.value(f)).value();
            if (!c.isEmpty() && c != f && nets.choiceOf(c).isEmpty())
                m_nets.put(c, nets.choiceOf(f));
        }
        m_folderCanon.swap(folderCanon);
    }
    QSet<QString> paths;
    QHash<QString, QString> canon;   // [hash-1] the disk is asked once per file, not for every file at every push
    for (const SharedFile &f : files)
        if (f.size > 0) {
            const QString c = *canon.insert(f.path, canonOrClean(f.path));   // [i77-618] asked by takeLists()
            if (!offByFolder(c) && !offByFolder(f.path))   // [net-611] G4 (the core leaves them out already: G1)
                paths.insert(c);
        }
    m_canon.swap(canon);
    m_sharedCanon = paths;   // [seed-611]
    ++m_counts.listsApplied;
    ownFilesChanged();      // [seed-611] made again from the snapshots of now
    QHash<QString, qint64> sizeOf;   // [seed-611] canonical path -> size, as the library gives it
    for (const SharedFile &f : files)
        if (f.size > 0)
            sizeOf.insert(m_canon.value(f.path), f.size);
    m_lastSharedSizes = sizeOf;   // [i77c-618] for the sweep that confirms a deleted file
    sweepPrivateOrigins(sizeOf);  // [seed-611]
    sweepEndedWithRow();          // [seed-611] step 2
    keySeeds(files, paths);       // [onepass-618] bt_file_pass.cpp
    // [net-3] a library file seeded as a torrent that is no longer shared (or every one of them, with
    // bt/seedLibrary off) stops being offered at once: its peers' rows end with the reason, the torrent
    // goes; a file still being hashed for it is dropped when the hash is done
    // [iss-47] B6 one whose folder is offline stays: the worker pauses it until the file is back in the list
    QList<QPair<QString, QString>> drop;
    QSet<QString> offlineSeeds;
    QList<QPair<QString, QString>> offered;   // [seed-611] its file is offered with the torrent it came from
    // [seedkeep-617] the size and time of each file in the list before this one, made when a seed is kept the first time
    QHash<QString, KeptAs> before;
    bool beforeMade = false;
    auto listedBefore = [&](const QString &c) {
        if (!beforeMade) {
            beforeMade = true;
            for (const SharedFile &f : previous)
                if (f.size > 0)
                    before.insert(previousCanon.value(f.path, f.path), KeptAs{f.size, f.mtime.isValid() ? f.mtime.toMSecsSinceEpoch() : -1, f.hashes.sha1});
        }
        return before.value(c);
    };
    QHash<QString, qint64> mtimeOf;   // [seedkeep-617] of the kept ones that are listed again
    QHash<QString, QByteArray> sha1Of;   // [hashkeep-618] and the library's SHA-1 of them now
    if (!m_keptAs.isEmpty())
        for (const SharedFile &f : files)
            if (const QString c = m_canon.value(f.path); m_keptAs.contains(c)) {
                mtimeOf.insert(c, f.mtime.isValid() ? f.mtime.toMSecsSinceEpoch() : -1);
                sha1Of.insert(c, f.hashes.sha1);
            }
    // [seedkeep-617] back with another size or time than it had when it went (the size of its torrent when that is not
    // known: not listed in this session before it went). Not seen in the list between (a quick reading by the library)
    auto backChanged = [&](const QString &path, const QString &id) {
        const auto k = m_keptAs.constFind(path);
        if (k == m_keptAs.cend())
            return false;
        const TorrentSnapshot sn = m_snap.value(id);
        const qint64 had = k->size >= 0 ? k->size : sn.totalSize > 0 ? sn.totalSize : -1;
        // the time it had when its torrent was made (in its record) when it was not listed: one of 6.16 has none
        const qint64 hadMs = k->mtimeMs >= 0 ? k->mtimeMs : sn.seededMtimeMs > 0 ? sn.seededMtimeMs : -1;
        const qint64 mtime = mtimeOf.value(path, -1);
        // [hashkeep-618] the library's hashes known then and now: the size and the SHA-1 decide (the library gives a file
        // whose time a system moved its new time with the same hashes, and reads one whose time changed otherwise)
        if (!k->sha1.isEmpty() && !sha1Of.value(path).isEmpty())
            return (had >= 0 && had != sizeOf.value(path, -1)) || k->sha1 != sha1Of.value(path);
        return (had >= 0 && had != sizeOf.value(path, -1)) || (hadMs >= 0 && mtime >= 0 && hadMs != mtime);
    };
    // [onepass-618] r2: a library seed whose file is listed with another content key (size + SHA-1) than its torrent was
    // made of: the library read it again and its bytes changed (it may never have left the list: read again between two
    // lists). The same notion as backChanged's "size + library SHA-1", for a file that stayed listed
    auto keyChanged = [&](const QString &path, const QString &id) {
        const QString had = m_seedKeys.value(id);
        const auto l = m_listedKeys.constFind(path);
        return !had.isEmpty() && l != m_listedKeys.cend() && !l->key.isEmpty() && l->key != had;
    };
    QList<QPair<QString, QString>> changed;
    // [seedcopy-618] the same file shared at two places (a copy: the same name and bytes, so the same torrent): one place
    // that leaves the list while the other is listed takes only itself out of the index, never the torrent (before, the
    // torrent went and the copy that stayed was read again, its uploads ended; at every cycle of a drive). The torrent
    // made at the place that left goes on from the copy (seedFromCopy)
    QStringList forget;
    QList<QPair<QString, QString>> fromCopy;   // torrent id, the listed copy it seeds from now
    auto madeAt = [this](const QString &path, const QString &id) {   // the torrent's record is of this place
        const auto s = m_snap.constFind(id);
        return s != m_snap.cend() && s->seededPath == path;
    };
    // [onepass-618] r2: torrents made at once of the library's read (takeFilePass) for a file not listed then: named now,
    // or (r3) ended by the first list made after that read that does not name it
    for (auto it = m_madeAhead.begin(); it != m_madeAhead.end();)
        it = paths.contains(it.key()) || m_lastSharedNo > it.value() ? m_madeAhead.erase(it) : std::next(it);
    m_seeds.forEach([&](const QString &path, const QString &id) {
        const bool listed = paths.contains(path);
        // [seedkeep-617] kept while its file is offline or away, unless BitTorrent is switched off for its folder
        const bool keep = !listed && m_offline.contains(path) && !offByFolder(path);
        const QString copy = seedLibrary && !listed ? m_seeds.pathIn(id, paths) : QString();
        if (!copy.isEmpty()) {   // [seedcopy-618]
            if (keep) {   // its place stays known: back as it was, it is a copy again without a reading
                if (!m_keptAs.contains(path))
                    m_keptAs.insert(path, listedBefore(path));
            } else {
                forget << path;
            }
            if (madeAt(path, id))
                fromCopy << qMakePair(id, copy);
        } else if (seedLibrary && !listed && !keep && m_madeAhead.contains(path)) {
            // r2: made a moment ago of the library's read: this list was made before it (r3: one whose file is offline or
            // away is held as any other, below)
        } else if (!seedLibrary || (!listed && !keep)) {
            drop << qMakePair(path, id);
        } else if (!listed) {
            offlineSeeds.insert(id);
            if (!m_keptAs.contains(path))
                m_keptAs.insert(path, listedBefore(path));
        } else if (backChanged(path, id) || keyChanged(path, id)) {
            if (madeAt(path, id))
                changed << qMakePair(path, id);
            else   // [seedcopy-618] a copy back with another size or time: read again as a file of its own, its torrent stays
                forget << path;
        } else if (offeredByOrigin(path, sizeOf.value(path, -1))) {
            offered << qMakePair(path, id);
        }
    });
    for (const auto &c : std::as_const(changed)) {   // [seedkeep-617] paused while it was away: no uploads to end
        qCInfo(lcBt) << "not seeding" << userText(c.first) << "as" << c.second << "any more: it is back with another size or time, its torrent is made again";
        removeTorrent(c.second, false);
    }
    const TypedText why = seedLibrary ? MX_TT("Stopped: the file is no longer shared")
                                      : MX_TT("Stopped: shared files are not offered on BitTorrent any more");
    for (const auto &d : std::as_const(drop))
        dropSeed(d.first, d.second, seedLibrary);
    for (const auto &d : std::as_const(offered)) {   // [seed-611] one an earlier version made beside the original
        qCInfo(lcBt) << "not seeding" << userText(d.first) << "as a torrent of its own any more: it is offered with the torrent it came from";
        Worker *w = m_worker;
        const QString id = d.second;
        //: Uploads, BitTorrent: why an upload ended; the shared file was also seeded as a torrent OctoMX made of it,
        //: and is now offered only with the torrent it was downloaded with
        toWorker([w, id] { w->endUploads(id, MX_TT("Stopped: the file is offered with the torrent it came from")); });
        removeTorrent(id, false);
    }
    for (const QString &p : std::as_const(forget))   // [seedcopy-618] only that place: its torrent stays
        m_seeds.forgetPath(p);
    for (const auto &m : std::as_const(fromCopy)) {   // [seedcopy-618]
        const QString id = m.first;
        if (!m_snap.contains(id))   // it went above
            continue;
        qint64 mtimeMs = -1;
        for (const SharedFile &f : files)
            if (m_canon.value(f.path) == m.second) {
                mtimeMs = f.mtime.isValid() ? f.mtime.toMSecsSinceEpoch() : -1;
                break;
            }
        // (the copy may have been taken out above: back with another size or time than it went with)
        if (m_seeds.idOf(m.second) == id && seedFromCopy(id, m.second, sizeOf.value(m.second, -1), mtimeMs))
            continue;
        // not known to be the same file now: as before, the torrent goes and the copy is read again (once)
        qCInfo(lcBt) << "not seeding" << id << "any more: the place it was made at left the list, its copy is read again";
        Worker *w = m_worker;
        toWorker([w, id, why] { w->endUploads(id, why); });
        removeTorrent(id, false);
    }
    for (auto it = m_copyRead.begin(); it != m_copyRead.end();)   // [seedcopy-618] of the copies that are still one
        it = m_seeds.idOf(it.key()) == it->id ? std::next(it) : m_copyRead.erase(it);
    for (auto it = m_keptAs.begin(); it != m_keptAs.end();)   // [seedkeep-617] back as it was, or its seed went
        it = paths.contains(it.key()) || !m_seeds.hasPath(it.key()) ? m_keptAs.erase(it) : std::next(it);
    // [seed-611] a torrent without its row with a file in a shared folder that is away waits for it, as a library seed
    // ([seedkeep-617] not for a file away below a folder that is there: that one ends it, as before)
    for (auto it = m_snap.cbegin(); it != m_snap.cend(); ++it) {
        if (!it->noRow || m_offline.isEmpty())
            continue;
        const QDir dir(it->savePath);
        for (const TorrentFile &tf : it->files) {
            if (!(tf.priority > 0 || (tf.size > 0 && tf.done >= tf.size && !padFile(tf))))   // [mine-614b] one it has whole is served too
                continue;
            const QString p = QDir::cleanPath(dir.filePath(QDir::fromNativeSeparators(tf.path)));
            if (m_offline.contains(p) && !m_away.contains(p)) {
                offlineSeeds.insert(it.key());
                break;
            }
        }
    }
    m_seedWanted = seedLibrary ? paths : QSet<QString>();
    for (auto it = m_libraryDupes.begin(); it != m_libraryDupes.end();)   // the download went, or its file
        it = paths.contains(it.key()) && m_snap.contains(it.value()) ? std::next(it) : m_libraryDupes.erase(it);
    // [mine-614b] the files of its torrents that are out of the list because a download of OctoMX holds them (it may
    // write into them): the library says so, at the same moment as the list (both are read on this thread, from one
    // state of it). Those are not unshared: the worker does not stop a torrent for them
    QSet<QString> held;
    {
        QHash<QString, QString> heldCanon;   // [i77-618] asked by takeLists()
        for (const QString &p : heldPaths()) {
            const QString c = *heldCanon.insert(p, canonOrClean(p));
            if (offByFolder(p) || offByFolder(c))   // the user switched BitTorrent off for its folder: not held
                continue;
            if (!c.isEmpty() && !paths.contains(c))
                held.insert(c);
        }
        m_heldCanon.swap(heldCanon);
    }
    m_takenOfflineSeeds = offlineSeeds;   // [i77-618] for unshareAtOnce()
    m_takenHeld = held;
    // finished downloads whose shared files left the list stop seeding (the worker knows their files)
    {
        Worker *w = m_worker;
        toWorker([w, paths, offlineSeeds, nets = m_nets, held, known = m_ctx.library != nullptr] {
            w->applySharing(paths, offlineSeeds, nets, held, known);
        });
    }
    // [onepass-618] r2: the kept torrents are aged after the files have taken theirs (agePushed() at the end)
    const auto aged = qScopeGuard([this] { agePushed(); });
    if (!seedLibrary)
        return;
    if (m_privateFrozen) {   // [seed-611] which files came from private torrents cannot be told now
        qCWarning(lcBt) << "no shared file is seeded as a torrent of OctoMX: the files of private torrents cannot be read";
        return;
    }
    for (const SharedFile &f : files) {
        if (f.size <= 0)
            continue;
        const QString c = m_canon.value(f.path);
        if (m_seeds.hasPath(c) || m_hashing.contains(c) || m_libraryDupes.contains(c))
            continue;
        if (offeredByOrigin(c, f.size, f.path))   // [seed-611] with the torrent it came from, or a private torrent's
            continue;
        if (usePushed(f, c) || askLibrary(f, c))   // [onepass-618] the library's read gives its pieces: none here
            continue;
        QString err;
        startSeed(f.path, &err, true, c);   // [i77-618] the file is looked at by the hashing thread
    }
}

// [iss-47] audit point 4: kept for torrentTrace(); a torrent that went takes its trace along
void BtPlugin::wTraces(const QHash<QString, TorrentTrace> &traces)
{
    for (auto it = traces.cbegin(); it != traces.cend(); ++it)
        if (m_snap.contains(it.key()))
            m_traces.insert(it.key(), it.value());
}

// [iss-47] B6 the library's offline files (their folder is not there), before the list that leaves them out: in the
// spelling of the list that had them (the disk cannot be asked for the real path of a file that is not there)
void BtPlugin::setOfflineFiles(const QStringList &paths)
{
    if (paths != m_lastOffline)   // [i77-618] a drive came or went: the real paths of the shared folders are asked again
        m_folderCanon.clear();
    m_lastOffline = paths;   // [net-611] for the session of the torrents only over I2P, also one made later
    if (m_hidden)
        m_hidden->setOfflineFiles(paths);
    m_offlineWaits = true;
    takeLists();   // [i77-618] the paths not known are asked off this thread
}

void BtPlugin::applyOffline(const QStringList &paths)
{
    // [seedkeep-617] or as it was found when it went (through a link the disk would give the link's spelling now); only
    // the paths of now are kept
    QSet<QString> now;
    QHash<QString, QString> as;
    for (const QString &p : paths) {
        const QString c = canonOrClean(p);   // [i77-618] asked by takeLists()
        as.insert(p, c);
        now.insert(c);
    }
    m_offlineAs.swap(as);
    if (now.size() != m_offline.size())
        qCInfo(lcBt) << "shared files offline:" << now.size();
    m_offline.swap(now);
    m_away.clear();   // [seedkeep-617] those of them that are away (setAwayFiles(), told just before)
    for (const QString &p : std::as_const(m_lastAway))
        if (const auto it = m_offlineAs.constFind(p); it != m_offlineAs.cend())
            m_away.insert(it.value());
}

// [seedkeep-617] of the offline files, those away below a shared folder that is there (not a folder offline): a library
// seed is kept for them too, a torrent without its row is not (as before: its file is gone). Taken by setOfflineFiles()
void BtPlugin::setAwayFiles(const QStringList &paths)
{
    m_lastAway = paths;
    if (m_hidden)
        m_hidden->setAwayFiles(paths);
}

void BtPlugin::cancelUpload(const QString &uploadId)
{
    // "bt:<infohash>/<n>:<ip:port>"
    const QString ep = uploadId.section(QLatin1Char(':'), 2);
    QString host;
    int port = 0;
    if (parseHostPort(ep, &host, &port, 0)) {
        Worker *w = m_worker;
        toWorker([w, host] { w->banPeerAddress(host); });
    }
    emit uploadFinished(uploadId);
}

// ------------------------------------------------------------------------------------------------ adding
QString BtPlugin::defaultSaveDir() const
{
    QString d;
    if (m_ctx.settings)
        d = m_ctx.settings->value(QString(keys::transfers::IncomingDir)).toString();
    if (d.isEmpty())
        d = m_ctx.profileDir.isEmpty() ? m_dataDir + QStringLiteral("/downloads") : m_ctx.profileDir + QStringLiteral("/downloads");
    return d;
}

QString BtPlugin::addTorrent(const QString &uri, const QByteArray &torrentFile, const QString &saveDir, bool paused,
                             const QList<int> &wantedFiles, QString *error)
{
    auto fail = [&](const QString &e) {
        if (error)
            *error = e;
        return QString();
    };
    if (!m_inited)
        return fail(MX_TR("BitTorrent plugin not initialised"));
    auto atp = std::make_shared<lt::add_torrent_params>();
    Record rec;
    rec.savePath = QDir::cleanPath(saveDir.isEmpty() ? defaultSaveDir() : saveDir);
    QByteArray bytes = torrentFile;
    const QString u = uri.trimmed();
    if (bytes.isEmpty() && !u.isEmpty() && !u.startsWith(QLatin1String("magnet:"), Qt::CaseInsensitive)) {
        if (u.startsWith(QLatin1String("http://"), Qt::CaseInsensitive) || u.startsWith(QLatin1String("https://"), Qt::CaseInsensitive)) {
            fetchUrl(u, saveDir, paused, wantedFiles);
            if (error)
                error->clear();
            return QString();   // pending → urlTorrentAdded / urlTorrentFailed
        }
        const QUrl url(u);
        const QString local = url.isLocalFile() ? url.toLocalFile() : u;
        if (!QFileInfo(local).isFile())
            return fail(MX_TR("Unsupported link or file not found: %1").arg(outsideText(u)));
        bytes = readFile(local, kMaxTorrentFile);
        if (bytes.isEmpty())
            return fail(MX_TR("Cannot read \"%1\"").arg(outsideText(local)));
    }
    if (!bytes.isEmpty()) {
        lt::error_code ec;
        *atp = lt::load_torrent_buffer(lt::span<char const>(bytes.constData(), bytes.size()), ec, lt::load_torrent_limits{});
        if (ec || !atp->ti)
            return fail(MX_TR("Invalid .torrent: %1").arg(QString::fromStdString(ec.message())));
    } else if (u.startsWith(QLatin1String("magnet:"), Qt::CaseInsensitive)) {
        lt::error_code ec;
        lt::parse_magnet_uri(u.toStdString(), *atp, ec);
        if (ec)
            return fail(MX_TR("Invalid magnet link: %1").arg(QString::fromStdString(ec.message())));
        rec.uri = u;
        rec.name = QString::fromStdString(atp->name);
        // [parent-files] its metadata was fetched for "Files Of This Torrent..." (bt_probe.cpp): not fetched again
        if (const auto ti = cachedMeta(hexId(atp->info_hashes))) {
            atp->ti = std::make_shared<lt::torrent_info>(*ti);
            qCInfo(lcBt).noquote() << "magnet" << hexId(atp->info_hashes).left(8) << "starts with the metadata fetched before";
        }
        addExtraTrackers(*atp, m_cfg.extraTrackers);   // [trk-1]
    } else {
        return fail(MX_TR("Nothing to add (no magnet link and no .torrent data)"));
    }
    if (paused)
        atp->flags = (lt::torrent_flags::default_flags | lt::torrent_flags::paused) & ~lt::torrent_flags::auto_managed;
    else
        atp->flags = (lt::torrent_flags::default_flags | lt::torrent_flags::auto_managed) & ~lt::torrent_flags::paused;
    return addParams(atp, rec, torrentFile.isEmpty() ? bytes : torrentFile, wantedFiles, error);
}

QString BtPlugin::addParams(std::shared_ptr<lt::add_torrent_params> atp, Record rec, const QByteArray &torrentBytes,
                            const QList<int> &wanted, QString *error)
{
    const lt::info_hash_t ih = atp->ti ? atp->ti->info_hashes() : atp->info_hashes;
    if (!ih.has_v1() && !ih.has_v2()) {
        if (error)
            *error = MX_TR("No info-hash");
        return QString();
    }
    const QString id = hexId(ih);
    if (hiddenSide(id)) {   // [i2p-1] it is there over I2P only and stays so: nothing of it is announced openly
        if (error)
            error->clear();
        return id;
    }
    // [i2p-616] its record "only over I2P" is on the disk, but the hidden session does not have it (the record could not
    // be read at this start, [seed-611] keeps it as it is), and the engine may still say open (the program was killed
    // between the session's write and the engine's). Not added openly from a link, a .torrent, the engine's restart of it
    // or a shared file: it would be announced with the open peer id. A move from the hidden session (m_addHeld) is none
    if (!m_isHidden && !m_addHeld && !m_snap.contains(id) && hiddenRecordUnread(id)) {
        qCWarning(lcBt) << "torrent" << id.left(8) << "has a record only over I2P that was not read: not added openly";
        if (error)
            //: [i2p-616] the error of a torrent that is "Only Over I2P" but whose record could not be read at this start
            //: (a lock or a virus scanner on the file): it is not added to the normal network. Shown in the Transfers row
            //: (Error) or where the torrent was added
            *error = MX_TR("This torrent is only over I2P, and its record cannot be read now. It is tried again at the next start.");
        return QString();
    }
    if (m_snap.contains(id)) {
        // duplicate: merge trackers, keep everything else
        const std::vector<std::string> tr = atp->trackers;
        if (!tr.empty()) {
            Worker *w = m_worker;
            const bool link = !atp->ti;   // [trk-1]
            toAdd(id, [w, id, tr, link] { w->mergeTrackers(id, tr, link); });
        }
        return id;
    }
    rec.id = id;
    const quint64 gen = ++m_genNext;   // [readd-617]
    m_gen.insert(id, gen);
    m_pausedHere.remove(id);   // [i2p-2] a new add starts from what it is given (a move gives the pause after this)
    m_prioritySent.remove(id);
    m_wantedSent.remove(id);
    auto *open = m_isHidden ? qobject_cast<BtPlugin *>(parent()) : nullptr;
    if (open) open->m_hiddenLeft.remove(id);   // [i2p-616] in the hidden session again
    if (m_trackerEdits.contains(id))   // [trk-1] ([i2p-1] a torrent moved here brings its own in rec)
        rec.trackers = m_trackerEdits.take(id);
    else if (open && open->m_trackerEdits.contains(id))
        rec.trackers = open->m_trackerEdits.take(id);   // [i2p-1] changed before it was added, then added "only over I2P"
    // [iss-12] renamed before it was added (the worker takes each file where it is), also when it is then
    // added "only over I2P" (the names were given to the open side)
    if (m_nameEdits.contains(id))
        rec.names = m_nameEdits.take(id);
    else if (open && open->m_nameEdits.contains(id))
        rec.names = open->m_nameEdits.take(id);
    // [iss-12] the names of its files, decided before it can write: a .torrent now, a magnet link at its metadata
    // (it downloads nothing until then, Record::namesDecided); a library seed's file is the library's
    QString namesText;
    if (!rec.seededPath.isEmpty()) {
        rec.namesDecided = true;
    } else if (!rec.namesDecided && gateAnswer(id, m_addingFromUrl) == 1) {
        // [ask-612] the engine decides first (a .torrent now, a magnet link at its metadata): held from the add
        // (Worker::holdForNames), also over a restart (Record::engineNames)
        rec.engineNames = true;
        m_namesGated.insert(id, false);
        gateNoted();
    } else if (!rec.namesDecided && atp->ti && atp->ti->is_valid()) {
        const lt::file_storage &fs = atp->ti->layout();
        QMap<int, QPair<QString, qint64>> files;
        for (int i = 0; i < fs.num_files(); ++i)
            if (!fs.pad_file_at(lt::file_index_t(i)))
                files.insert(i, qMakePair(cleanRel(filePathOf(fs, rec.names, i)), qint64(fs.file_size(lt::file_index_t(i)))));
        QStringList told;
        const QMap<int, QString> free = freeNames(id, rec.savePath, files, &told);
        for (auto it = free.cbegin(); it != free.cend(); ++it) {
            if (it.value() == cleanRel(QString::fromStdString(fs.file_path(lt::file_index_t(it.key())))))
                rec.names.remove(it.key());
            else
                rec.names.insert(it.key(), it.value());
        }
        rec.namesDecided = true;
        namesText = namesNotice(told);
    }
    rec.i2p = m_addAlso ? 1 : 0;   // [i2p-1]
    if (m_addAlso)
        noteAlso(id, true);
    rec.added = QDateTime::currentDateTime();
    if (rec.name.isEmpty() && atp->ti)
        rec.name = QString::fromStdString(atp->ti->name());
    atp->save_path = rec.savePath.toStdString();
    atp->flags &= ~lt::torrent_flags::duplicate_is_error;
    if (!m_cfg.pex)
        atp->flags |= lt::torrent_flags::disable_pex;
    if (m_cfg.superSeeding)
        atp->flags |= lt::torrent_flags::super_seeding;
    // [str-1] a stream cache is never allocated in full
    const bool streamCache = !m_streamDir.isEmpty() && QDir::cleanPath(rec.savePath).startsWith(m_streamDir + QLatin1Char('/'));
    atp->storage_mode = (m_cfg.preallocate && !streamCache) ? lt::storage_mode_allocate : lt::storage_mode_sparse;
    atp->max_connections = m_cfg.maxConnectionsPerTorrent;
    atp->max_uploads = m_cfg.maxUploadsPerTorrent;
    stripWebSeeds(*atp, m_cfg.webSeeds);   // [net-3]
    if (!wanted.isEmpty() && !rec.namesDecided) {
        rec.wantFiles = wanted;   // [iss-12] given when its names are decided (Worker::decideNames)
    } else if (!wanted.isEmpty()) {
        int n = 0;
        if (atp->ti)
            n = atp->ti->num_files();
        else
            for (int i : wanted)
                n = qMax(n, i + 1);
        atp->file_priorities.assign(std::size_t(n), lt::dont_download);
        for (int i : wanted)
            if (i >= 0 && i < n && !(atp->ti && atp->ti->layout().pad_file_at(lt::file_index_t(i))))
                atp->file_priorities[std::size_t(i)] = lt::default_priority;
        atp->flags |= lt::torrent_flags::default_dont_download;
    }
    if (!m_isHidden && (m_addHeld || (atp->flags & lt::torrent_flags::paused)))   // [i2p-1] see Record::notRun
        rec.notRun = true;
    if (m_isHidden && !m_addHeld && !atp->ti)   // [i2p-1] a new magnet link, not one moved here: see Record::takeNothing
        rec.takeNothing = true;
    TorrentSnapshot snap = snapshotFromParams(*atp, rec);
    namesOnSnapshot(snap, rec.names);   // [iss-12] the next add sees them at once
    if (m_isHidden) snap.ranOpenly = false;
    if (m_started && !(atp->flags & lt::torrent_flags::paused) && rec.startAfter <= QDateTime::currentMSecsSinceEpoch()) {   // [i2p-1] see snapshotFromParams()
        snap.state = atp->ti ? TransferState::FindingSources : TransferState::FindingSources;
        snap.statusText = atp->ti ? MX_TR("Starting") : MX_TR("Fetching metadata");
    }
    showI2pWait(snap);
    m_snap.insert(id, snap);
    m_order.append(id);
    if (atp->ti && !rec.seededPath.isEmpty())
        m_seedTi.insert(id, atp->ti);   // [iss-9] the object libtorrent keeps: its hashes once in memory
    else if (atp->ti)
        m_pieceHashes.insert(id, v1PieceHashes(*atp->ti));
    if (!rec.seededPath.isEmpty())
        m_seeds.note(rec.seededPath, id);
    AddRequest req;
    req.id = id;
    req.atp = atp;
    req.rec = rec;
    req.torrentFile = torrentBytes;
    req.wantedFiles = wanted;
    req.held = m_addHeld;
    req.namesText = namesText;
    req.gen = gen;
    Worker *w = m_worker;
    // [readd-617] the removal of a private torrent waits for the note of its files (flushPrivateOrigins): written now,
    // so that the removal of an earlier add of this id reaches the worker before this add and what follows it
    // [i77-618] the notes are written on a thread now: the add waits behind the removals that wait for them, and
    // [i77c-618] the commands for it that follow wait behind the add (toWorker keeps the order)
    toWorker([w, req] { w->addTorrent(req); });
#ifdef MX_TEST_HOOKS
    for (auto it = m_testLateHeld.begin(); it != m_testLateHeld.end();) {   // [readd-617] setLateRemovalsForTests: now, late
        if (it->first != id) {
            ++it;
            continue;
        }
        const quint64 late = it->second;
        it = m_testLateHeld.erase(it);
        QTimer::singleShot(0, this, [this, id, late] { wTorrentRemoved(id, late); });
    }
#endif
    if (error)
        error->clear();
    return id;
}

void BtPlugin::fetchUrl(const QString &url, const QString &saveDir, bool paused, const QList<int> &wanted)
{
    if (!m_nam)
        m_nam = new QNetworkAccessManager(this);
    mx::netpolicy::applyTo(m_nam, m_ctx.settings);   // [net-2] .torrent files: through the proxy / the adapter
    QNetworkRequest req{QUrl(url)};
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("%1/%2").arg(m_cfg.clientName, m_cfg.clientVersion));
    req.setTransferTimeout(60000);
    // [maps-618] its redirects: never from the internet into this computer or its network (mx/net_policy.h)
    QNetworkReply *reply = mx::netpolicy::sendLink(m_nam, req, m_ctx.settings);
    connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 got, qint64 total) {
        if (got > kMaxTorrentFile || total > kMaxTorrentFile)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, url, saveDir, paused, wanted] {
        reply->deleteLater();
        QString err;
        if (mx::netpolicy::redirectedHome(reply)) {
            err = mx::netpolicy::redirectedHomeText();
        } else if (reply->error() != QNetworkReply::NoError) {
            err = reply->errorString();
        } else {
            const QByteArray data = reply->readAll();
            m_addingFromUrl = url;   // [ask-612] the download that asked for this address holds its names
            const QString id = addTorrent(QString(), data, saveDir, paused, wanted, &err);
            m_addingFromUrl.clear();
            if (!id.isEmpty()) {
                emit m_events->urlTorrentAdded(url, id);
                return;
            }
            if (err.isEmpty())
                err = MX_TR("not a .torrent file");
        }
        qCInfo(lcBt) << "fetching" << userText(url) << "failed:" << err;
        emit m_events->urlTorrentFailed(url, err);
        emit m_events->torrentError(url, err);
    });
}

// ------------------------------------------------------------------------------------------------ commands
void BtPlugin::removeTorrent(const QString &id, bool deleteFiles)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->removeTorrent(id, deleteFiles);
    if (!m_snap.contains(id))
        return;
    if (m_isHidden)   // [i2p-616] see m_hiddenLeft
        if (auto *open = qobject_cast<BtPlugin *>(parent())) open->m_hiddenLeft.insert(id);
    // [seed-611] its files stay: a private torrent's are never offered with a torrent of OctoMX. Noted first: the
    // torrent leaves the session once the note is on the disk (flushPrivateOrigins)
    const bool afterNote = !deleteFiles && notePrivateOrigin(m_snap.value(id));
    m_rowlessEnded.remove(id);
    ownFilesChanged();
    m_snap.remove(id);
    m_traces.remove(id);   // [iss-47]
    m_order.removeAll(id);
    m_pieceHashes.remove(id);
    m_seedTi.remove(id);
    m_confirmed.remove(id);
    m_dirty.remove(id);
    m_seeds.forgetId(id);
    m_editsSent.remove(id);   // [flaky-1]
    m_resumedHere.remove(id);   // [flaky-1]
    m_pausedHere.remove(id);   // [i2p-2]
    m_prioritySent.remove(id);
    m_wantedSent.remove(id);
    m_namesGated.remove(id);   // [ask-612]
    m_namesGiven.remove(id);
    m_orphanSince.remove(id);
    // [readd-617] also these now, not at the worker's report: an add of the id that comes before it starts without them
    m_metaEmitted.remove(id);
    m_namesOverlay.remove(id);
    m_noRowWord.remove(id);
    m_renaming.remove(id);   // its answer is of the add removed now (dropped when the id was added again meanwhile)
    Worker *w = m_worker;
    const quint64 gen = m_gen.value(id, 0);   // [readd-617] this add of it, not one that may follow
    const bool quiet = m_moving.contains(id, gen);   // [i2p-1] to the other session: nobody is told that it stopped
    // [i77c-618] after the note of its files (and after every command given before it); every later command waits behind
    // [ghost-618] r4 leaving from now: the guard does not judge it while the note is written. r6 every removal, at once
    // (not by toWorker: that waits behind the commands held for a note): nothing more is fetched, no "blocked" line
    if (w)
        QMetaObject::invokeMethod(w, [w, id, gen, quiet] { w->leavingSoon(id, gen, !quiet); }, Qt::QueuedConnection);
    if (afterNote)
        m_afterPrivateSave << AfterNotes{[this, id, deleteFiles, quiet, gen] {   // (sent by sendWaiting: in its turn)
            if (Worker *now = m_worker)
                QMetaObject::invokeMethod(now, [now, id, deleteFiles, quiet, gen] { now->removeTorrent(id, deleteFiles, quiet, gen); },
                                          Qt::QueuedConnection);
        }, true};
#ifdef MX_TEST_HOOKS
    else if (m_testRemoveDelayMs > 0)   // [i77e-618] setRemoveDelayForTests
        QTimer::singleShot(m_testRemoveDelayMs, this, [this, id, deleteFiles, quiet, gen] {
            if (Worker *now = m_worker)
                QMetaObject::invokeMethod(now, [now, id, deleteFiles, quiet, gen] { now->removeTorrent(id, deleteFiles, quiet, gen); },
                                          Qt::QueuedConnection);
        });
#endif
    else
        toWorker([w, id, deleteFiles, quiet, gen] { w->removeTorrent(id, deleteFiles, quiet, gen); });
}

void BtPlugin::pauseTorrent(const QString &id)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->pauseTorrent(id);
    auto it = m_snap.find(id);
    if (it == m_snap.end())
        return;
    it->paused = true;
    m_pausedHere.insert(id);   // [i2p-2] keepPaused()
    if (!it->finished) {
        it->state = TransferState::Paused;
        it->statusText = MX_TR("Paused");
    }
    it->rateDownBps = it->rateUpBps = 0;
    noteChanged(id);
    Worker *w = m_worker;
    toAdd(id, [w, id] { w->pauseTorrent(id); });
}

void BtPlugin::resumeTorrent(const QString &id)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->resumeTorrent(id);
    auto it = m_snap.find(id);
    if (it == m_snap.end())
        return;
    it->paused = false;
    m_pausedHere.remove(id);   // [i2p-2]
    if (!m_isHidden) {   // [i2p-1] it announces as soon as it runs: from now on it cannot become "only"
        it->ranOpenly = true;
        m_resumedHere.insert(id);   // [flaky-1] keepRanOpenly()
    }
    if (it->state == TransferState::Paused || it->state == TransferState::Error) {
        it->state = TransferState::FindingSources;
        it->statusText = MX_TR("Resuming");
    }
    noteChanged(id);
    Worker *w = m_worker;
    toAdd(id, [w, id] { w->resumeTorrent(id); });
}

// [iss-5] see TorrentBackend::setSeedingPaused (the snapshot shows it at once, the worker applies it)
bool BtPlugin::setSeedingPaused(const QString &id, bool paused)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->setSeedingPaused(id, paused);
    auto it = m_snap.find(id);
    if (it == m_snap.end())
        return false;
    it->seedPaused = paused;
    if (paused)   // [i2p-2] keepPaused()
        m_pausedHere.insert(id);
    else
        m_pausedHere.remove(id);
    if (!paused && it->notSeeding == seedLimitReachedText())
        it->notSeeding.clear();   // [iss-47] the worker lets it seed again, the limit counted from now
    if (paused) {
        it->paused = true;
        it->rateDownBps = it->rateUpBps = 0;
        if (it->finished)
            it->statusText = MX_TR("Completed, paused");
    }
    noteChanged(id);
    Worker *w = m_worker;
    toAdd(id, [w, id, paused] { w->setSeedingPaused(id, paused); });
    return true;
}

void BtPlugin::setWantedFiles(const QString &id, const QList<int> &indexes)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->setWantedFiles(id, indexes);
    if (!m_snap.contains(id))
        return;
    m_wantedSent.insert(id, indexes);   // [i2p-2]
    m_snap[id].refusedFiles.clear();   // [btfix11-618] of the wish before
    Worker *w = m_worker;
    toAdd(id, [w, id, indexes] { w->setWantedFiles(id, indexes); });
}

void BtPlugin::setTorrentPriority(const QString &id, int priority)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->setTorrentPriority(id, priority);
    if (!m_snap.contains(id))
        return;
    m_prioritySent.insert(id, priority);   // [i2p-2]
    Worker *w = m_worker;
    toAdd(id, [w, id, priority] { w->setPriority(id, priority); });
}

void BtPlugin::recheck(const QString &id, unsigned how)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->recheck(id, how);
    if (!m_snap.contains(id))
        return;
    Worker *w = m_worker;
    toAdd(id, [w, id, how] { w->recheck(id, how); });   // [crashlie-618] r2m
}

// [after-files]
void BtPlugin::dropFiles(const QString &id, const QList<int> &files)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->dropFiles(id, files);
    if (!m_snap.contains(id) || files.isEmpty())
        return;
    Worker *w = m_worker;
    toAdd(id, [w, id, files] { w->dropFiles(id, files); });
}

void BtPlugin::dropFilesDone(const QString &id, bool removed)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->dropFilesDone(id, removed);
    if (!m_snap.contains(id))
        return;
    Worker *w = m_worker;
    toAdd(id, [w, id, removed] { w->dropFilesDone(id, removed); });
}

// [engine-3] libtorrent move_storage (never overwrites: fail_if_exist) → torrentStorageMoved
bool BtPlugin::moveStorage(const QString &id, const QString &newSaveDir)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->moveStorage(id, newSaveDir);
    if (!m_snap.contains(id) || newSaveDir.trimmed().isEmpty())
        return false;
    if (m_renaming.contains(id) || m_snap.value(id).renaming)   // [iss-12] its files are moving
        return false;
    const QString dir = QDir::cleanPath(QDir(newSaveDir).absolutePath());
    if (!QDir().mkpath(dir))
        return false;
    Worker *w = m_worker;
    toAdd(id, [w, id, dir] { w->moveStorage(id, dir); });
    return true;
}

// [btaway-618] round 6: "the files are here now" for a torrent held for its folder (Worker::takeHeldAt)
// [btaway-618] not reachable in 6.18: see docs/status (Download::takeHeldAt refuses a torrent)
bool BtPlugin::takeHeldAt(const QString &id, const QString &dir)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->takeHeldAt(id, dir);
    if (!m_snap.contains(id) || m_snap.value(id).folderWaiting.isEmpty() || dir.trimmed().isEmpty())
        return false;
    const QString d = QDir::cleanPath(QDir(dir).absolutePath());
    if (!QFileInfo(d).isDir())
        return false;
    Worker *w = m_worker;
    toAdd(id, [w, id, d] { w->takeHeldAt(id, d); });
    return true;
}

// [net-611] the engine took up a cut move and leaves the torrent where it is
void BtPlugin::cutMoveSettled(const QString &id)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->cutMoveSettled(id);
    if (!m_snap.contains(id))
        return;
    Worker *w = m_worker;
    toAdd(id, [w, id] { w->cutMoveSettled(id); });
}

void BtPlugin::wStorageMoved(const QString &id, const QString &path, bool ok, const QString &error)
{
    auto it = m_snap.find(id);
    if (ok && it != m_snap.end())
        it->savePath = path;
    qCInfo(lcBt).noquote() << "move storage" << id.left(8) << (ok ? "done:" : "failed:") << (ok ? userText(path) : error);
    emit m_events->torrentStorageMoved(id, path, ok, error);
}

void BtPlugin::reannounce(const QString &id)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->reannounce(id);
    if (!m_snap.contains(id))
        return;
    Worker *w = m_worker;
    toAdd(id, [w, id] { w->reannounce(id); });
}

// [iss-51] Force Reannounce
bool BtPlugin::announceNow(const QString &id, std::function<void(const AnnounceResult &)> done)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->announceNow(id, std::move(done));
    if (!m_snap.contains(id))
        return false;
    m_announceAsked[id] << std::move(done);
    Worker *w = m_worker;
    toAdd(id, [w, id] { w->announceNow(id); });
    return true;
}

void BtPlugin::wAnnounced(const QString &id, const AnnounceResult &r)
{
    const auto waiting = m_announceAsked.take(id);
    for (const auto &f : waiting)
        if (f) f(r);
}

// [trk-1] the rest is in bt_trackers.cpp
bool BtPlugin::requestTrackers(const QString &id)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->requestTrackers(id);
    if (!m_snap.contains(id))
        return false;
    Worker *w = m_worker;
    toAdd(id, [w, id] { w->requestTrackers(id); });
    return true;
}

bool BtPlugin::editTrackers(const QString &id, const TrackerEdit &edit)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1] there the worker keeps only trackers inside I2P
        return h->editTrackers(id, edit);
    if (!m_snap.contains(id)) {
        m_trackerEdits.insert(id, edit);
        return true;
    }
    Worker *w = m_worker;
    toAdd(id, [w, id, edit] { w->editTrackers(id, edit); });
    m_editsSent.insert(id, edit);   // [flaky-1]
    return true;
}

QByteArray BtPlugin::pieceHash(const QString &id, int piece) const
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->pieceHash(id, piece);
    if (const auto ti = m_seedTi.value(id)) {   // [iss-9]
        if (piece < 0 || piece >= ti->num_pieces() || !ti->info_hashes().has_v1())
            return QByteArray();
        const lt::sha1_hash h = ti->hash_for_piece(lt::piece_index_t(piece));
        return QByteArray(h.data(), int(h.size()));
    }
    const QByteArray &h = m_pieceHashes.value(id);
    if (piece < 0 || qint64(piece) * 20 + 20 > h.size())
        return QByteArray();
    return h.mid(piece * 20, 20);
}

void BtPlugin::reservePieces(const QString &id, const QList<int> &pieces, bool reserve)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->reservePieces(id, pieces, reserve);
    if (!m_snap.contains(id) || pieces.isEmpty())
        return;
    Worker *w = m_worker;
    toAdd(id, [w, id, pieces, reserve] { w->reserve(id, pieces, reserve); });
}

// [dl-1] libtorrent's sequential_download flag + top priority for the first / last band pieces
bool BtPlugin::setDownloadOrder(const QString &id, bool sequential, bool firstLast)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->setDownloadOrder(id, sequential, firstLast);
    if (!m_snap.contains(id))
        return false;
    Worker *w = m_worker;
    toAdd(id, [w, id, sequential, firstLast] { w->setOrder(id, sequential, firstLast); });
    return true;
}

// [str-1] streaming: libtorrent's piece deadlines (time-critical pieces) and piece priorities
bool BtPlugin::setStreamPieces(const QString &id, const QList<QPair<int, int>> &pieceDeadlines, bool restrict, int mode)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->setStreamPieces(id, pieceDeadlines, restrict, mode);
    if (!m_snap.contains(id))
        return false;
    Worker *w = m_worker;
    toAdd(id, [w, id, pieceDeadlines, restrict, mode] { w->setStream(id, pieceDeadlines, restrict, mode); });
    return true;
}

bool BtPlugin::confirmPiecesOnDisk(const QString &id, const QList<int> &pieces)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->confirmPiecesOnDisk(id, pieces);
    // true also for a torrent that is not known at this moment (the session restarts): the caller
    // asks again, and must not take "unsupported" from it
    if (!m_worker)
        return true;
    Worker *w = m_worker;
    toAdd(id, [w, id, pieces] { w->confirmOnDisk(id, pieces); });
    return true;
}

namespace {
// [flush-1] test seam MX_BT_TEST_FLUSH_ANSWER: "never" (no answer), "second" (none before the second ask),
// "late:<ms>" (each answer that much later). Asks counted per torrent on the facade's thread
QHash<QString, int> &flushSeamAsks()
{
    static QHash<QString, int> asks;
    static QString mode;
    if (const QString now = qEnvironmentVariable("MX_BT_TEST_FLUSH_ANSWER"); now != mode) {   // counted anew per mode
        mode = now;
        asks.clear();
    }
    return asks;
}
}

bool BtPlugin::flushTorrent(const QString &id)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->flushTorrent(id);
    if (!m_worker || !m_snap.contains(id))
        return false;
    ++flushSeamAsks()[id];
    Worker *w = m_worker;
    toAdd(id, [w, id] { w->flush(id); });
    return true;
}

// [ghost-618] before init() (RealCore): the worker gets it with its creation, and a restored torrent is held in its add
void BtPlugin::expectRows()
{
    m_expectRows = true;
    if (m_hidden)
        m_hidden->expectRows();
    Worker *w = m_worker;   // after init(): what is in the session already is judged at the tells (guardJudge)
    const QString net = m_isHidden ? QStringLiteral("BitTorrent over I2P") : QStringLiteral("BitTorrent");
    toWorker([w, net] { w->setExpectRows(true, net); });
}

void BtPlugin::setStreamCacheDir(const QString &dir)
{
    if (m_hidden)
        m_hidden->setStreamCacheDir(dir);
    m_streamDir = QDir::cleanPath(dir);
    Worker *w = m_worker;
    const QString d = m_streamDir;
    toWorker([w, d] { w->setStreamCacheDir(d); });
}

void BtPlugin::injectPiece(const QString &id, int piece, const QByteArray &data)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->injectPiece(id, piece, data);
    Worker *w = m_worker;
    toAdd(id, [w, id, piece, data] { w->inject(id, piece, data); }, [w, id, piece] { w->injectNotNow(id, piece); });
}

void BtPlugin::addPeer(const QString &id, const QString &endpoint)
{
    if (BtPlugin *h = hiddenSide(id))   // [i2p-1]
        return h->addPeer(id, endpoint);
    Worker *w = m_worker;
    toAdd(id, [w, id, endpoint] { w->addPeer(id, endpoint); });
}

// ------------------------------------------------------------------------------------------------ seeding local files
bool BtPlugin::startSeed(const QString &path, QString *error, bool background, const QString &canon)
{
    const QFileInfo fi(path);
    auto fail = [&](const QString &e) {
        if (error)
            *error = e;
        return false;
    };
    if (!m_inited)
        return fail(MX_TR("BitTorrent plugin not initialised"));
    // [i77-618] a file of the library's list (its real path known): looked at by the hashing thread (one of a list
    // that cannot be read goes as one that fails here: without a word, asked again with the next list)
    const bool lookThere = background && !canon.isEmpty();
    if (!lookThere) {
        if (!fi.exists() || !fi.isFile())
            return fail(MX_TR("File not found: %1").arg(outsideText(path)));
        if (!fi.isReadable())
            return fail(MX_TR("File not readable: %1").arg(outsideText(path)));
        if (fi.size() <= 0)
            return fail(MX_TR("Cannot seed an empty file"));
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly))
            return fail(MX_TR("Cannot open %1: %2").arg(outsideText(path), f.errorString()));
    }
    const QString c = lookThere ? canon : canonicalPath(path);
    if (error)
        error->clear();
    const QString existing = m_seeds.idOf(c);
    if (!existing.isEmpty() && m_snap.contains(existing)) {
        QMetaObject::invokeMethod(this, [this, path, existing] { emit m_events->seedReady(path, existing); }, Qt::QueuedConnection);
        return true;
    }
    if (m_hashing.contains(c))
        return true;
    m_hashing.insert(c);
    ++m_counts.seedHashes;
    const QString name = fi.fileName();
    const qint64 sizeHere = lookThere ? -1 : fi.size();
    auto cancel = m_cancelHashing;
    const auto gate = background ? m_gate : nullptr;
    const auto job = m_gateJob;
    const QString creator = QStringLiteral("%1 %2").arg(m_cfg.clientName, m_cfg.clientVersion);
    (background ? m_libraryPool : m_hashPool).start([this, c, name, sizeHere, cancel, gate, job, background, creator] {
        if (background)
            mx::background::lowerThread(mx::background::Level::Idle);
        const auto turn = qScopeGuard([gate, job] { if (gate) gate->fileDone(*job); });   // [pub-618] the next long read's turn
        qint64 size = sizeHere;
        if (size < 0) {   // [i77-618] the checks of startSeed(), here
            const QFileInfo at(c);
            QFile f(c);
            size = at.size();
            if (!at.isFile() || !at.isReadable() || size <= 0 || !f.open(QIODevice::ReadOnly)) {
                if (!cancel->load())
                    QMetaObject::invokeMethod(this, [this, c] {
                        m_hashing.remove(c);
                        --m_counts.seedHashes;
                    }, Qt::QueuedConnection);
                return;
            }
        }
        QString err;
        QByteArray out;
        qint64 madeMs = 0;   // [seedkeep-617] the file's time, the same before and after the reading
        // the program ends (nobody waits for an answer), or only the library stopped: then the file is
        // asked for again with the next list of shared files
        auto stopped = [&] {
            if (!cancel->load())
                QMetaObject::invokeMethod(this, [this, c] { m_hashing.remove(c); }, Qt::QueuedConnection);
        };
        try {
            constexpr qint64 Block = 2 * 1024 * 1024;
            if (gate)
                gate->onFile(*job, c);   // [hash-614b] its job is this file's now: a rename's hold on the last one does not stop it
            if (gate && gate->mustWait(*job) && !gate->wait(*job))
                return stopped();
            const QDateTime modified = QFileInfo(c).lastModified();
            mx::background::Reader in(Block);
            if (!in.open(c))
                throw std::runtime_error(in.errorString().toStdString());
            if (gate)
                gate->onFile(*job, c);   // [hash-612] the disk below it decides how fast too
            std::vector<lt::create_file_entry> files;
            files.emplace_back(name.toStdString(), size);
            lt::create_torrent ct(std::move(files), 0, lt::create_torrent::v1_only);
            const int n = ct.num_pieces();
            QByteArray buf(Block, Qt::Uninitialized);
            QElapsedTimer report, clock;
            report.start();
            clock.start();
            lt::hasher h;
            int piece = 0, inPiece = 0;
            qint64 hashed = 0;
            for (;;) {
                if (cancel->load())
                    return;
                if (gate && gate->mustWait(*job)) {   // paused: the file is not held open meanwhile
                    in.close();
                    if (!gate->wait(*job))
                        return stopped();
                    if (!in.open(c, hashed))
                        throw std::runtime_error(in.errorString().toStdString());
                    clock.start();
                }
                const qint64 got = in.read(buf.data());
                const qint64 readUs = clock.nsecsElapsed() / 1000;
                if (got < 0)
                    throw std::runtime_error(in.errorString().toStdString());
                if (got == 0)
                    break;
                for (qint64 at = 0; at < got && piece < n;) {
                    const int len = ct.piece_size(lt::piece_index_t(piece));
                    const int take = int(qMin<qint64>(got - at, len - inPiece));
                    h.update(buf.constData() + at, take);
                    at += take;
                    inPiece += take;
                    if (inPiece == len) {
                        ct.set_hash(lt::piece_index_t(piece++), h.final());
                        h.reset();
                        inPiece = 0;
                    }
                }
                hashed += got;
                if (report.elapsed() >= 250 || hashed >= size) {
                    report.restart();
                    QMetaObject::invokeMethod(this, [this, c, hashed, size] { emit m_events->seedProgress(c, hashed, size); },
                                              Qt::QueuedConnection);
                }
                if (gate && !gate->pace(*job, got, clock.nsecsElapsed() / 1000, readUs))
                    return stopped();
                clock.start();
            }
            in.close();
            const QFileInfo after(c);
            if (piece != n || hashed != size || after.size() != size || after.lastModified() != modified)
                throw std::runtime_error("the file changed while it was hashed");
            madeMs = modified.toMSecsSinceEpoch();
            ct.set_creator(creator.toStdString().c_str());
            const lt::entry e = ct.generate();
            std::vector<char> v;
            lt::bencode(std::back_inserter(v), e);
            out = QByteArray(v.data(), int(v.size()));
        } catch (const std::exception &e) {
            err = QString::fromLocal8Bit(e.what());
        }
        if (cancel->load())
            return;
        QMetaObject::invokeMethod(this, [this, c, out, err, madeMs] { onSeedHashed(c, out, err, madeMs); }, Qt::QueuedConnection);
    });
    return true;
}

// [iss-9] both directions in step: an id is found without going through every seeded file
void BtPlugin::SeedIndex::note(const QString &path, const QString &id)
{
    ++m_steps;
    const auto it = m_byPath.constFind(path);
    if (it != m_byPath.constEnd()) {
        if (it.value() == id)
            return;
        m_byId.remove(it.value(), path);
    }
    m_byPath.insert(path, id);
    m_byId.insert(id, path);
}

void BtPlugin::SeedIndex::forgetId(const QString &id)
{
    for (const QString &p : m_byId.values(id)) {
        ++m_steps;
        m_byPath.remove(p);
    }
    m_byId.remove(id);
}

void BtPlugin::SeedIndex::forgetPath(const QString &path)
{
    ++m_steps;
    const auto it = m_byPath.find(path);
    if (it == m_byPath.end())
        return;
    m_byId.remove(it.value(), path);
    m_byPath.erase(it);
}

void BtPlugin::onSeedHashed(const QString &path, const QByteArray &torrent, const QString &error, qint64 madeMs)
{
    m_hashing.remove(path);
    if (m_haveShared && !m_seedWanted.contains(path)) {   // [net-3] unshared while it was hashed
        qCInfo(lcBt) << "not seeding" << userText(path) << ": no longer shared";
        emit m_events->seedFailed(path, MX_TR("no longer shared"));
        return;
    }
    if (offeredByOrigin(path, QFileInfo(path).size())) {   // [seed-611] its torrent came meanwhile
        qCInfo(lcBt) << "not seeding" << userText(path) << "as a torrent of its own: it is offered with the torrent it came from";
        //: why a shared file is not seeded as a torrent of its own: it is offered with the torrent it was downloaded with
        emit m_events->seedFailed(path, MX_TR("offered with the torrent it came from"));
        return;
    }
    QString err = error;
    if (err.isEmpty()) {
        auto atp = std::make_shared<lt::add_torrent_params>();
        lt::error_code ec;
        *atp = lt::load_torrent_buffer(lt::span<char const>(torrent.constData(), torrent.size()), ec, lt::load_torrent_limits{});
        if (ec) {
            err = QString::fromStdString(ec.message());
        } else {
            // [bt-defaults] not auto-managed: a shared file seeds for as long as it is shared, outside libtorrent's
            // queue (see Worker::runAgain)
            // [bt-2] and not announced on the LAN (see add_torrent_alert in Worker::handleAlert)
            // [iss-47] round 3: nor by libtorrent on the DHT: they take turns there (Worker::libDhtTick)
            atp->flags = (lt::torrent_flags::default_flags | lt::torrent_flags::seed_mode
                          | lt::torrent_flags::upload_mode   // [lt-1] never written to
                          | lt::torrent_flags::disable_lsd | lt::torrent_flags::disable_dht)
                         & ~(lt::torrent_flags::paused | lt::torrent_flags::auto_managed);
            Record rec;
            rec.savePath = QFileInfo(path).absolutePath();
            rec.seededPath = path;
            rec.seededMtimeMs = madeMs;   // [seedkeep-617]
            rec.contentKey = seedKeyFor(path, atp->ti->total_size(), madeMs);   // [onepass-618]
            // [net-3] the same torrent is already here (a finished download lying in a shared folder):
            // it stays the user's download, seeded under bt/seedCompleted and stopped when its file
            // leaves the shares, never taken over (and later removed) as a library seed
            const QString existing = hexId(atp->ti->info_hashes());
            if (m_snap.contains(existing) && !m_seeds.hasId(existing)) {   // [iss-9] one lookup, not a list per file
                m_libraryDupes.insert(path, existing);
                emit m_events->seedReady(path, existing);
                return;
            }
            // [seedkeep-617] the same torrent kept for a place that is away (the file moved within the shares under its
            // name, or a copy of it is away): it is this file's now, at its place here
            if (m_haveShared && m_seeds.hasId(existing) && !m_seeds.anyPathIn(existing, m_seedWanted)) {
                qCInfo(lcBt) << "seeding" << existing << "from" << userText(path) << "now: its file at the place it was made is away";
                removeTorrent(existing, false);
            }
            const bool copy = m_seeds.hasId(existing);   // [seedcopy-618] the torrent is here, made at another place
            const qint64 size = atp->ti->total_size();
            const QString id = addParams(atp, rec, torrent, {}, &err);
            if (!id.isEmpty()) {
                m_seeds.note(path, id);
                if (!rec.contentKey.isEmpty())   // [onepass-618]
                    m_seedKeys.insert(id, rec.contentKey);
                if (copy && id == existing)
                    m_copyRead.insert(path, CopyRead{id, size, madeMs});
                qCInfo(lcBt) << "seeding" << userText(path) << "as" << id;
                emit m_events->seedReady(path, id);
                return;
            }
        }
    }
    qCInfo(lcBt) << "seedLocalFile" << userText(path) << "failed:" << err;
    emit m_events->seedFailed(path, err);
}

// [seedcopy-618] The place a library seed was made at left the list, a copy of its file is listed: the torrent goes on
// from the copy without a reading, when the copy is known to be its file. The copy was read in this session and made
// this very torrent (the same id: the same name, size and SHA-1 of every piece), and it is listed now with the size and
// time it had at that reading. Then the torrent's record, .torrent and resume data are those of the copy's place: it is
// removed and added again there ([readd-617]: the add waits for the removal; its own record is written over the one
// removed). Nothing of a user's file is moved, written or removed (removeTorrent(id, false)). In seed mode, as when it
// was made: libtorrent checks each piece it sends (a piece that does not match makes it check the whole file).
// False: not known to be the same file now, nothing done
bool BtPlugin::seedFromCopy(const QString &id, const QString &to, qint64 size, qint64 mtimeMs)
{
    const auto r = m_copyRead.constFind(to);
    if (r == m_copyRead.cend() || r->id != id || r->size <= 0 || r->size != size || r->mtimeMs <= 0 || r->mtimeMs != mtimeMs)
        return false;
    const std::shared_ptr<const lt::torrent_info> ti = m_seedTi.value(id);
    if (m_snap.value(id).seedPaused   // [iss-5] paused by the user: not started again by a new add
        || !ti || !ti->is_valid() || ti->num_files() != 1 || ti->total_size() != size
        || QString::fromStdString(ti->name()) != QFileInfo(to).fileName())
        return false;
    QByteArray bytes;
    auto atp = std::make_shared<lt::add_torrent_params>();
    try {
        lt::add_torrent_params p;
        p.ti = std::make_shared<lt::torrent_info>(*ti);
        const std::vector<char> tf = lt::write_torrent_file_buf(p, {});
        bytes = QByteArray(tf.data(), int(tf.size()));
        lt::error_code ec;
        *atp = lt::load_torrent_buffer(lt::span<char const>(bytes.constData(), bytes.size()), ec, lt::load_torrent_limits{});
        if (ec || !atp->ti || hexId(atp->ti->info_hashes()) != id)
            return false;
    } catch (const std::exception &) {
        return false;
    }
    // as onSeedHashed()
    atp->flags = (lt::torrent_flags::default_flags | lt::torrent_flags::seed_mode | lt::torrent_flags::upload_mode
                  | lt::torrent_flags::disable_lsd | lt::torrent_flags::disable_dht)
                 & ~(lt::torrent_flags::paused | lt::torrent_flags::auto_managed);
    Record rec;
    rec.savePath = QFileInfo(to).absolutePath();
    rec.seededPath = to;
    rec.seededMtimeMs = r->mtimeMs;
    rec.contentKey = m_seedKeys.value(id);   // [onepass-618]
    // its other places stay known (a copy away: back as it was, it is a copy of it again without a reading)
    QStringList others = m_seeds.pathsOf(id);
    others.removeAll(to);
    qCInfo(lcBt) << "seeding" << id << "from" << userText(to) << "now: a copy of its file, read in this session; the place it was made at left the list";
    removeTorrent(id, false);
    QString err;
    if (addParams(atp, rec, bytes, {}, &err) != id) {   // the copy is read again (setSharedFiles: not in m_seeds)
        qCWarning(lcBt) << "seeding" << id << "from a copy failed:" << err;
        return true;
    }
    for (const QString &p : std::as_const(others))
        m_seeds.note(p, id);
    return true;
}

// ------------------------------------------------------------------------------------------------ worker → main
void BtPlugin::noteChanged(const QString &id)
{
    const qint64 now = m_clock.elapsed();
    const qint64 last = m_lastChanged.value(id, -100000);
    if (now - last >= 1000) {
        m_lastChanged.insert(id, now);
        m_dirty.remove(id);
        emit m_events->torrentChanged(id);
    } else {
        m_dirty.insert(id);
    }
}

void BtPlugin::flushChanged()
{
    if (m_dirty.isEmpty())
        return;
    const qint64 now = m_clock.elapsed();
    const QSet<QString> dirty = m_dirty;
    for (const QString &id : dirty) {
        if (!m_snap.contains(id)) {
            m_dirty.remove(id);
            continue;
        }
        if (now - m_lastChanged.value(id, -100000) >= 1000) {
            m_dirty.remove(id);
            m_lastChanged.insert(id, now);
            emit m_events->torrentChanged(id);
        }
    }
}

void BtPlugin::wTorrentAdded(const TorrentSnapshot &snap, const QString &seededPath)
{
    if (snap.i2pMode == 1 && m_restoring)   // [i2p-1]
        noteAlso(snap.id, true);
    if (!m_snap.contains(snap.id)) {
        if (!m_restoring)
            return;   // removed in the meantime
        m_order.append(snap.id);
    }
    TorrentSnapshot &s = m_snap[snap.id];
    s = snap;
    keepRanOpenly(s);   // [flaky-1]
    keepPaused(s);   // [i2p-2]
    keepNoRowWord(s);   // [mine-614e]
    showI2pWait(s);
    if (!seededPath.isEmpty())
        m_seeds.note(seededPath, snap.id);
    if (!m_confirmed.contains(snap.id)) {
        m_confirmed.insert(snap.id);
        emit m_events->torrentAdded(snap.id);
    } else {
        noteChanged(snap.id);
    }
}

// [iss-9] see WorkerSink::wLibraryBatch(). A seed the user's side removed meanwhile is not taken back
void BtPlugin::wLibraryBatch(const QList<RestoredSeed> &seeds, const QList<QPair<QString, QString>> &notRestored)
{
    QList<QPair<QString, QString>> toLook;   // [i77-618] (id, seeded path)
    for (const RestoredSeed &r : seeds) {
        if (!wCurrent(r.snap.id, 0))   // [readd-617] removed and added again since: the add since is the torrent
            continue;
        const bool replaced = r.recordId != r.snap.id && m_snap.contains(r.recordId);   // the record held another torrent
        if (!m_snap.contains(r.snap.id) && !replaced)
            continue;
        if (replaced)
            forgetQuietly(r.recordId);
        ++m_counts.libraryArrived;
        m_restoring = replaced;
        wTorrentAdded(r.snap, r.seededPath);
        m_restoring = false;
        if (!r.seededPath.isEmpty())
            emit m_events->seedRestored(r.seededPath, r.snap.id);   // [pubview] B2
        if (r.snap.hasMetadata)
            wTorrentMetadata(r.snap.id, QByteArray(), r.snap, r.ti);
        if (m_haveShared && !r.seededPath.isEmpty())   // [seed-611] made by an earlier version beside the original
            toLook << qMakePair(r.snap.id, r.seededPath);
    }
    // [i77-618] the real path and size of each are asked on a thread (a question to the disk each, per restored seed)
    if (!toLook.isEmpty()) {
        QHash<QString, quint64> gens;   // [i77c-618] the adds looked at: one removed and added again meanwhile is not this one
        for (const auto &p : std::as_const(toLook))
            gens.insert(p.first, m_gen.value(p.first, 0));
        m_pathPool.start([this, toLook, gens, cancel = m_cancelPaths] {
            QList<std::tuple<QString, QString, qint64>> seen;
            for (const auto &p : toLook) {
                if (cancel->load()) return;
                const QString c = canonicalPath(p.second);
                seen << std::make_tuple(p.first, c, QFileInfo(c).size());
            }
            QMetaObject::invokeMethod(this, [this, seen, gens] {
                for (const auto &one : seen) {
                    const QString id = std::get<0>(one), c = std::get<1>(one);
                    if (!m_snap.contains(id) || m_gen.value(id, 0) != gens.value(id) || !offeredByOrigin(c, std::get<2>(one)))
                        continue;
                    qCInfo(lcBt) << "not seeding" << userText(c) << "as a torrent of its own any more: it is offered with the torrent it came from";
                    Worker *w = m_worker;
                    //: Uploads, BitTorrent: why an upload ended; the shared file was also seeded as a torrent OctoMX made of
                    //: it, and is now offered only with the torrent it was downloaded with
                    toWorker([w, id] { w->endUploads(id, MX_TT("Stopped: the file is offered with the torrent it came from")); });
                    removeTorrent(id, false);
                }
            }, Qt::QueuedConnection);
        });
    }
    for (const auto &g : notRestored) {   // as a bad record at the start: gone without a word, seeded again
        if (!m_snap.contains(g.second))
            continue;
        forgetQuietly(g.second);
        QString err;
        if (m_haveShared && m_seedWanted.contains(g.first) && !m_seeds.hasPath(g.first) && !m_libraryDupes.contains(g.first)) {
            // [onepass-618] r2: asked of the library first (one read there for every network that wants one), as applyList
            const auto f = std::find_if(m_lastShared.cbegin(), m_lastShared.cend(),
                                        [&](const SharedFile &l) { return m_canon.value(l.path) == g.first; });
            if (f != m_lastShared.cend() && askLibrary(*f, g.first))
                continue;
            startSeed(g.first, &err, true, canonOrClean(g.first));   // [i77-618] its checks on the hashing thread
        }
    }
}

// [iss-9] a torrent that was announced at the start and does not come: nobody counts its uploads twice
void BtPlugin::forgetQuietly(const QString &id)
{
    m_snap.remove(id);
    m_traces.remove(id);   // [iss-47]
    m_order.removeAll(id);
    m_pieceHashes.remove(id);
    m_seedTi.remove(id);
    m_confirmed.remove(id);
    m_metaEmitted.remove(id);
    m_dirty.remove(id);
    m_seeds.forgetId(id);
    m_resumedHere.remove(id);   // [flaky-1]
    m_pausedHere.remove(id);   // [i2p-2]
    m_prioritySent.remove(id);
    m_wantedSent.remove(id);
}

void BtPlugin::wTorrentMetadata(const QString &id, const QByteArray &pieceHashes, const TorrentSnapshot &snapIn,
                                const std::shared_ptr<const lt::torrent_info> &ti, bool decide, bool engine)
{
    TorrentSnapshot snap = snapIn;
    std::function<void()> decideNow;
    if (decide && !m_namesGiven.contains(id) && (engine || m_namesGated.contains(id) || gateAnswer(id) == 1)) {
        // [ask-612] the engine decides (decideNames): the worker holds it until then. engine: held at its add (a restart
        // since): the engine's rows may not be read yet, the session never decides it before them (checkOrphans)
        m_namesGated.insert(id, true);
        gateNoted();
        decide = false;
    } else if (decide && m_namesGiven.contains(id)) {   // [ask-612] the engine decided before the session asked
        const QMap<int, QString> given = m_namesGiven.take(id);
        if (m_snap.contains(id)) {
            m_snap[id] = snap;
            m_namesGated.insert(id, true);
            decideNames(id, given);
            snap = m_snap.value(id);
        }
        decide = false;
    }
    if (decide) {   // [iss-12] its names now, before it can write (the worker holds it until decideNames)
        QMap<int, QPair<QString, qint64>> files;
        for (int i = 0; i < snap.files.size(); ++i) {
            const QString p = cleanRel(QDir::fromNativeSeparators(snap.files.at(i).path));
            if (!p.startsWith(QLatin1String(".pad/")) && !p.contains(QLatin1String("/.pad/")))
                files.insert(i, qMakePair(p, snap.files.at(i).size));
        }
        QStringList told;
        const QMap<int, QString> free = freeNames(id, snap.savePath, files, &told);
        const QString text = namesNotice(told);
        if (!free.isEmpty())
            m_namesOverlay.insert(id, free);   // until the worker has them: what the engine sees from now on
        overlayNames(snap);
        Worker *w = m_worker;
        decideNow = [w, id, free, text] { w->decideNames(id, free, text); };
    }
    // [del-1] posted once the engine has heard of the metadata (torrentMetadata below): it notes then which of the
    // torrent's files and folders are on the disk before the download (they stay when it is deleted), and libtorrent
    // writes nothing before decideNames. Posted first, the worker and libtorrent made the torrent's folder while the
    // engine looked (under wine every time: the folder counted as there before, its files went one by one and its
    // folders stayed)
    const auto decideLater = qScopeGuard([this, &decideNow] {
        if (decideNow) toWorker(decideNow);
    });
    if (!m_snap.contains(id))
        return;
    if (ti) {   // [iss-9]
        m_seedTi.insert(id, ti);
        m_pieceHashes.remove(id);
    } else {
        m_pieceHashes.insert(id, pieceHashes);
    }
    const auto it = m_snap.insert(id, snap);
    keepRanOpenly(*it);   // [flaky-1]
    keepPaused(*it);   // [i2p-2]
    keepNoRowWord(*it);   // [mine-614e]
    showI2pWait(*it);
    if (!m_metaEmitted.contains(id)) {
        m_metaEmitted.insert(id);
        emit m_events->torrentMetadata(id);
    }
    noteChanged(id);
    // [parent-files] "Files Of This Torrent..." waited for this download's metadata (bt_probe.cpp)
    BtPlugin *open = openSide();
    if (open && open->m_waitMeta.contains(id)) {
        const QHash<quint32, QByteArray> waiting = open->m_waitMeta.take(id);
        QList<BundleFile> files;
        for (int i = 0; i < snap.files.size(); ++i) {
            const QString p = QDir::fromNativeSeparators(snap.files.at(i).path);
            if (p.startsWith(QLatin1String(".pad/")) || p.contains(QLatin1String("/.pad/"))) continue;
            BundleFile f;
            f.path = p;
            f.size = snap.files.at(i).size;
            f.index = i;
            files << f;
        }
        for (auto w = waiting.cbegin(); w != waiting.cend(); ++w) open->answerFiles(w.key(), w.value(), snap.name, files);
    }
}

// [flaky-1] resumed here, it ran openly from that moment on (resumeTorrent()). A snapshot the worker took before it got
// to the resume said "never ran", and the torrent could be made "only" (resumed, then "only" a second later): until the
// worker says so itself, the resume's word holds
void BtPlugin::keepRanOpenly(TorrentSnapshot &s)
{
    if (!m_resumedHere.contains(s.id)) return;
    if (s.ranOpenly) m_resumedHere.remove(s.id);
    else s.ranOpenly = true;
}

// [i2p-2] the user's pause holds until the user resumes: a report of the worker taken before it got to the pause (or
// one libtorrent made before it paused the torrent) does not set it back. Only the flag: what the worker reports of
// its state (a check that runs, say) is shown as it is
void BtPlugin::keepPaused(TorrentSnapshot &s) const
{
    if (m_pausedHere.contains(s.id))
        s.paused = true;
}

// [mine-614e] the plugin's word on the row (keepWithoutRow, takeRowBack) that the worker has not settled yet: a report
// the worker made before it took the word (on its way here, or made while the worker was busy) does not set it back
void BtPlugin::keepNoRowWord(TorrentSnapshot &s) const
{
    if (const auto w = m_noRowWord.constFind(s.id); w != m_noRowWord.cend())
        s.noRow = w->noRow;
}

void BtPlugin::wSnapshots(const QList<TorrentSnapshot> &snaps)
{
    for (const TorrentSnapshot &s : snaps) {
        auto it = m_snap.find(s.id);
        if (it == m_snap.end())
            continue;
        *it = s;
        keepRanOpenly(*it);   // [flaky-1]
        keepPaused(*it);   // [i2p-2]
        keepNoRowWord(*it);   // [mine-614e]
        overlayNames(*it);   // [iss-12]
        showI2pWait(*it);
        noteChanged(s.id);
    }
}

void BtPlugin::wPieces(const QString &id, const QList<int> &finished, const QList<int> &failed)
{
    auto it = m_snap.find(id);
    if (it != m_snap.end())
        for (int p : finished)
            if (p >= 0 && p < it->have.size())
                it->have.setBit(p);
    for (int p : finished)
        emit m_events->torrentPieceFinished(id, p);
    for (int p : failed)
        emit m_events->torrentPieceFailed(id, p);
}

void BtPlugin::wFlushed(const QString &id)
{
    const QString seam = qEnvironmentVariable("MX_BT_TEST_FLUSH_ANSWER");   // [flush-1] read each time (tests change it)
    if (!seam.isEmpty()) {
        if (seam == QLatin1String("never")) return;
        if (seam == QLatin1String("second") && flushSeamAsks().value(id) < 2) return;
        if (seam.startsWith(QLatin1String("late:"))) {
            QTimer::singleShot(seam.mid(5).toInt(), m_events, [ev = m_events, id] { emit ev->torrentFlushed(id); });
            return;
        }
    }
    emit m_events->torrentFlushed(id);
}

void BtPlugin::wPiecesOnDisk(const QString &id, const QList<int> &pieces)
{
    for (int p : pieces)
        emit m_events->torrentPieceOnDisk(id, p);
}

void BtPlugin::wTorrentFinished(const TorrentSnapshot &snap)
{
    auto it = m_snap.find(snap.id);
    if (it == m_snap.end())
        return;
    *it = snap;
    keepRanOpenly(*it);   // [flaky-1]
    keepPaused(*it);   // [i2p-2]
    keepNoRowWord(*it);   // [mine-614e]
    overlayNames(*it);   // [iss-12]
    showI2pWait(*it);
    it->finished = true;
    emit m_events->torrentFinished(snap.id);
}

void BtPlugin::wNoRowSettled(const QString &id, quint64 seq)
{
    if (const auto w = m_noRowWord.constFind(id); w != m_noRowWord.cend() && w->seq == seq)
        m_noRowWord.erase(w);
}

void BtPlugin::wTorrentRemoved(const QString &id, quint64 gen)
{
#ifdef MX_TEST_HOOKS
    if (m_testLateRemovals && !m_snap.contains(id)) {   // [readd-617] setLateRemovalsForTests: until the id is added again
        qCInfo(lcBt) << "test hook: the report that torrent" << id.left(8) << "left is held until it is added again";
        m_testLateHeld.append(qMakePair(id, gen));
        return;
    }
#endif
    if (m_moving.remove(id, gen) > 0) {   // [i2p-1] its files are closed: the other session takes them
        if (wCurrent(id, gen)) {   // [readd-617] not when it came back here meanwhile (a move back: a new add)
            m_namesOverlay.remove(id);   // [iss-12]
            m_noRowWord.remove(id);   // [mine-614e]
            m_gen.remove(id);
        }
        BtPlugin *to = m_isHidden ? qobject_cast<BtPlugin *>(parent()) : m_hidden;
        Worker *w = to ? to->m_worker : nullptr;
        // [readd-617] not an add there that moves on again itself (moved back and forth): it never starts there, its own
        // report releases the add that follows it here
        if (w && !to->m_moving.contains(id, to->m_gen.value(id, 0)))
            to->toWorker([w, id] { w->releaseTorrent(id); });
        return;
    }
    if (!wCurrent(id, gen)) {
        // [readd-617] an earlier add of it left the session after the id was added again: what the plugin knows of the
        // torrent belongs to the new add, nothing of it goes. The removal is told all the same: the engine waits for it to
        // delete the files of the download it removed (whose rules keep what another download claims) and adds the
        // torrent of a download that took it up meanwhile anew (engine.cpp torrentGone, Download::torrentReAdd); one it
        // did not wait for leaves the download that holds the add since alone (holdsTorrent() is true for it)
        qCInfo(lcBt) << "torrent" << id.left(8) << "an earlier add of it left the session; the add since stays";
        emit m_events->torrentRemoved(id);
        return;
    }
    m_gen.remove(id);   // [readd-617] its reports are over
    m_namesOverlay.remove(id);   // [iss-12]
    m_noRowWord.remove(id);   // [mine-614e]
    noteAlso(id, false);
    if (m_snap.contains(id))   // [seed-611] removed by the worker (its seed limit, a file of it deleted or changed)
        notePrivateOrigin(m_snap.value(id));
    m_rowlessEnded.remove(id);
    ownFilesChanged();
    m_seeds.forgetId(id);   // [lt-1] removed by the worker
    m_pausedHere.remove(id);   // [i2p-2]
    m_prioritySent.remove(id);
    m_wantedSent.remove(id);
    m_snap.remove(id);
    m_traces.remove(id);   // [iss-47]
    m_order.removeAll(id);
    m_pieceHashes.remove(id);
    m_seedTi.remove(id);
    m_metaEmitted.remove(id);
    m_confirmed.remove(id);
    emit m_events->torrentRemoved(id);
}

void BtPlugin::wTorrentError(const QString &id, const QString &text)
{
    auto it = m_snap.find(id);
    if (it != m_snap.end())
        it->errorText = text;
    emit m_events->torrentError(id, text);
}

void BtPlugin::wStatus(const NetworkStatus &st, int dhtNodes)
{
    Q_UNUSED(dhtNodes)
    NetworkStatus s = st;
    if (!m_started && s.state != ConnState::Disconnected)
        s.state = ConnState::Disconnected;
    const bool serversToo = (m_status.peers > 0) != (s.peers > 0);
    m_status = s;
    emit statusChanged(m_status);
    if (serversToo)
        emit serversChanged();
}

void BtPlugin::wUploads(const QList<TransferInfo> &changed, const QStringList &finished)
{
    for (const TransferInfo &t : changed)
        emit uploadChanged(t);
    for (const QString &id : finished)
        emit uploadFinished(id);
}

void BtPlugin::wLog(const QString &text)
{
    emit logMessage(text);
}

void BtPlugin::wAccountDiscovery(qint64 down, qint64 up)
{
    if (!m_ctx.limiter) return;
    if (down > 0) m_ctx.limiter->accountExempt(RateLimiter::Down, Net::BitTorrent, down, 0);
    if (up > 0) m_ctx.limiter->accountExempt(RateLimiter::Up, Net::BitTorrent, up, 0);
}

// [limit-616] the peers that take data, as uploads of the shared upload limit (with those of the I2P session)
void BtPlugin::wFlows(int upPeers)
{
    m_upFlows = upPeers;
    // [limit-617] r2 not while stopped: the session's stats go on (paused), its end was told in stop()
    if (!m_ctx.limiter || m_manualRates || m_isHidden || !m_started) return;
    m_flowsClock.start();   // [limit-617] r4
    if (std::exchange(m_uploadHeld, false)) {   // [limit-617] r4 the worker answers again: its budget once more
        m_appliedDown = m_appliedUp = -1;
        qCInfo(lcBt) << "BitTorrent's worker reports again: libtorrent's uploads follow the upload limit again";
        pollRates();
    }
    m_reportsEnded = false;
    m_ctx.limiter->reportFlows(RateLimiter::Up, Net::BitTorrent, upPeers + (m_hidden ? m_hidden->m_upFlows : 0));
}

void BtPlugin::wWaiting(qint64 down, qint64 up)
{
    if (!m_ctx.limiter || m_manualRates) return;
    if (down > 0) m_ctx.limiter->reportWaiting(RateLimiter::Down, Net::BitTorrent, down);
    if (up > 0) m_ctx.limiter->reportWaiting(RateLimiter::Up, Net::BitTorrent, up);
}

void BtPlugin::wAccount(qint64 wireDown, qint64 wireUp, qint64 payloadDown, qint64 payloadUp)
{
    if (!m_ctx.limiter)
        return;
    if (wireDown > 0)
        m_ctx.limiter->accountTraffic(RateLimiter::Down, Net::BitTorrent, wireDown, payloadDown);
    if (wireUp > 0)
        m_ctx.limiter->accountTraffic(RateLimiter::Up, Net::BitTorrent, wireUp, payloadUp);
}

} // namespace bt
} // namespace mx
