// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/engine/part_store.h"

#include "core/engine/disposer.h"
#include "mxhash/hasher.h"
#include "mxhash/multi_hasher.h"
#include "mxhash/tiger_tree.h"
#include "mx/durable_file.h"
#include "mx/file_fate.h"
#include "mx/file_names.h"
#include "mx/log_text.h"
#include "mx/ui_text.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDeadlineTimer>
#include <QtCore/QDir>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QMutex>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QStorageInfo>
#include <QtCore/QThread>

#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <set>

namespace mx::engine {

namespace {
constexpr qint64 kUnknownEnd = qint64(1) << 60;

bool looksLikeDiskFull(const QString &path, qint64 need)
{
    const QStorageInfo si(QFileInfo(path).absolutePath());
    return si.isValid() && si.bytesAvailable() >= 0 && si.bytesAvailable() < qMax<qint64>(need, 1 << 20);
}

// [iss-12] avoid: names a torrent will write there (not on the disk yet), as taken as the files on the disk
QString uniqueTarget(const QString &dir, const QString &name, const QStringList &avoid)
{
    const QFileInfo fi(name);
    QString base = fi.completeBaseName();
    QString ext = fi.suffix();
    if (base.isEmpty()) { base = name; ext.clear(); }
    const bool cs = avoid.isEmpty() || names::caseSensitiveAt(dir);
    QSet<QString> avoided;
    for (const QString &a : avoid) avoided.insert(names::sameNameKey(a, cs));
    auto taken = [&](const QString &cand) {
        return QFileInfo::exists(cand) || avoided.contains(names::sameNameKey(QFileInfo(cand).fileName(), cs));
    };
    QString cand = QDir(dir).filePath(name);
    for (int i = 1; taken(cand) && i < 10000; ++i)
        cand = QDir(dir).filePath(ext.isEmpty() ? QStringLiteral("%1 (%2)").arg(base, QString::number(i))
                                                : QStringLiteral("%1 (%2).%3").arg(base, QString::number(i), ext));
    return cand;
}

bool moveFile(const QString &from, const QString &to, QString *err, bool allowCopy = true, bool *taken = nullptr)
{
    // [safe-1] test seam: MX_TEST_COPY_MOVE=1 behaves as if the target folder were on another volume
    static const bool copyOnly = qEnvironmentVariableIntValue("MX_TEST_COPY_MOVE") > 0;
    if (taken) *taken = false;
    // [iss-12] never over a file that appeared under the name after it was chosen (another download that
    // finished, a file the user put there): QFile::rename would copy over it when its own rename fails
    names::MoveResult mr = names::MoveResult::OtherVolume;
    if (!copyOnly) mr = names::renameNoReplace(from, to);
    if (mr == names::MoveResult::Done) {
        durable::noteRenamed(from, to);
        durable::syncDir(QFileInfo(to).absolutePath());
        return true;
    }
    if (mr == names::MoveResult::Exists) {
        if (taken) *taken = true;
        *err = QStringLiteral("target exists: %1").arg(to);
        return false;
    }
    if (!allowCopy) {   // [dl-1] a preview player still holds the file (Windows): wait instead of copying it
        *err = MX_TR("the file is open in another program");
        return false;
    }
    // [safe-1] different file system: a synced copy under a temporary name beside the target, renamed
    // when complete, then the source goes (a stop in between leaves no half file under the name)
    if (!durable::copyFile(from, to, err)) return false;
    QFile::remove(from);
    return true;
}

// [safe-1] the move to the target folder, announced beside the part file before it starts:
// "<target>\n<temporary copy>\n" (Download::resolveInterruptedMove finishes it after a stop)
bool writeMoveMarker(const QString &partPath, const QString &target)
{
    QFile m(PartStore::moveMarkerPath(partPath));
    if (!m.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    m.write((target + QLatin1Char('\n') + durable::copyTempName(target) + QLatin1Char('\n')).toUtf8());
    const bool ok = durable::syncFile(m);
    m.close();
    durable::syncDir(QFileInfo(partPath).absolutePath());
    return ok;
}
} // namespace

// [api-2] the test seam (see setTestHold)
namespace {
QMutex g_holdMutex;
PartStore::TestHold g_hold;
void testHold(const QString &step, const std::atomic<bool> *cancel)
{
    PartStore::TestHold h;
    {
        QMutexLocker l(&g_holdMutex);
        h = g_hold;
    }
    if (h) h(step, cancel);
}
} // namespace

void PartStore::setTestHold(TestHold hold)
{
    QMutexLocker l(&g_holdMutex);
    g_hold = std::move(hold);
}

namespace {
#ifdef MX_PART_STORE_TEST_HOOKS
QMutex g_failsMutex;
std::function<bool(bool)> g_syncFails;
#endif
// a sync of the part file (the periodic one, the closing one)
bool syncPart(QFile &f, bool closing)
{
#ifdef MX_PART_STORE_TEST_HOOKS
    std::function<bool(bool)> fails;
    {
        QMutexLocker l(&g_failsMutex);
        fails = g_syncFails;
    }
    if (fails && fails(closing)) return false;
#else
    Q_UNUSED(closing)
#endif
    return durable::syncFile(f);
}
} // namespace

#ifdef MX_PART_STORE_TEST_HOOKS
void PartStore::setTestSyncFails(std::function<bool(bool closing)> fails)
{
    QMutexLocker l(&g_failsMutex);
    g_syncFails = std::move(fails);
}
#endif

// [i77b-618] the path gate: the stores of one part file in the order they were made. Only the first runs its queue; the
// others hold theirs until every store before them has finished its last task after it was let go of. Waiters
// (afterPathFree) run once the stores that were there when they asked are done. Any thread (a store leaves the gate at
// the end of its last task, on the I/O side).
// [i77b-618] review r3: a store is in the gate of its path as spelled at once, and in the gate of its canonical path (its
// folder without links, plus its name) as soon as that is known: from a cache (no disk), or from a look at its folder on a
// pool thread, never on the window's thread and never under the gate's lock. Until then it does not run, nor does a newer
// store of the same file name (two spellings of one file share the name; part files are named by their download).
namespace {
struct GateWaiter {
    std::set<quint64> waitFor;   // the stores of the path when it asked
    QPointer<QObject> ctx;
    bool guarded = false;
    std::function<void()> fn;
};
struct GateEntry {
    IoQueue *io = nullptr;     // valid while the entry is there (a store leaves before its queue goes)
    QString folder, name, nameKey;
    QStringList keys;          // the gates it is in
    bool resolved = false;     // its canonical path is known (keys complete)
    bool provisional = false;  // ... from the nearest folder there (its folder was away): looked at again at its open
    bool held = false;
};
QMutex g_gateMutex;
QHash<QString, std::deque<quint64>> g_gates;   // key -> its stores' tickets, oldest first
std::map<quint64, GateEntry> g_entries;        // ticket -> its store
QList<GateWaiter> g_waiters;
int g_firing = 0;                              // waiters posted to the relay, not run yet: no store is let run before them
quint64 g_tickets = 0;
QObject *g_relay = nullptr;     // made on the main thread by the first store, never deleted: what the I/O side posts to
QSet<PartStore *> g_closing;    // main thread: let go of, not freed yet
QMutex g_folderMutex;
QHash<QString, QString> g_folders;   // a folder's spelling -> its canonical path (only folders that were there)
QHash<QString, QList<quint64>> g_looking;   // [i77b-618] r4: a folder being looked at -> the stores waiting for its answer
#ifdef MX_PART_STORE_TEST_HOOKS
std::atomic<int> g_lookMs{0};
#endif

// the folder without links: its nearest existing folder made canonical, the rest as spelled (not there yet: made by open).
// *there: the folder itself was there
QString canonicalFolder(const QString &folder, bool *there)
{
    *there = false;
    QString head = folder;
    QStringList tail;
    for (int i = 0; i < 128; ++i) {
        const QString c = QFileInfo(head).canonicalFilePath();
        if (!c.isEmpty()) {
            *there = tail.isEmpty();
            QString r = c;
            for (auto it = tail.crbegin(); it != tail.crend(); ++it) r = QDir(r).filePath(*it);
            return r;
        }
        const QFileInfo hi(head);
        const QString up = hi.absolutePath();
        if (up == head || hi.fileName().isEmpty()) break;
        tail << hi.fileName();
        head = up;
    }
    return folder;
}

QString cachedFolder(const QString &folder)
{
    QMutexLocker l(&g_folderMutex);
    return g_folders.value(folder);
}

// the look at the disk (a pool thread, or a store's I/O thread); the caller caches it, only when the folder was there
// (review r3: a key made from the nearest folder while it was away would stay for the run)
QString lookUpFolder(const QString &folder, bool *there)
{
#ifdef MX_PART_STORE_TEST_HOOKS
    if (const int ms = g_lookMs.load(); ms > 0) QThread::msleep(ulong(ms));
#endif
    return canonicalFolder(folder, there);
}

QString keyIn(const QString &folder, const QString &name) { return pathKey(QDir(folder).filePath(name)); }

// the keys a caller on the window's thread can know without a look: as spelled, and the cached canonical one
QStringList knownKeys(const QString &path)
{
    const QFileInfo fi(path);   // (no look at the disk: a string)
    QStringList keys{pathKey(fi.absoluteFilePath())};
    const QString canon = cachedFolder(fi.absolutePath());
    if (!canon.isEmpty()) {
        const QString k = keyIn(canon, fi.fileName());
        if (k != keys.first()) keys << k;
    }
    return keys;
}

// under the gate's lock
void addKey(quint64 t, GateEntry &e, const QString &key)
{
    if (e.keys.contains(key)) return;
    e.keys << key;
    std::deque<quint64> &g = g_gates[key];
    g.insert(std::upper_bound(g.begin(), g.end(), t), t);
}

// under the gate's lock: the store may run its queue
bool canRun(quint64 t, const GateEntry &e)
{
    if (!e.resolved || g_firing > 0) return false;
    // an older store of the same name whose key is not sure may be this file under another spelling: not known yet, or made
    // from the nearest folder there while its folder was away (review r4: its real key comes only at its open, and a store
    // let go of after its open never looks again). Part files are named by their download: one name is one download, so
    // waiting for it (until its key is sure, or its end) is always right
    for (auto it = g_entries.cbegin(); it != g_entries.cend() && it->first < t; ++it)
        if ((!it->second.resolved || it->second.provisional) && it->second.nameKey == e.nameKey) return false;
    for (const QString &k : e.keys) {
        const auto g = g_gates.constFind(k);
        if (g == g_gates.cend() || g->empty() || g->front() != t) return false;
        for (quint64 o : *g) {
            if (o == t) continue;
            const auto oe = g_entries.find(o);
            if (oe != g_entries.end() && !oe->second.held) return false;   // (one that runs already: see rekeyIfAway)
        }
    }
    return true;
}

// fn on the main thread (the relay never goes, so a post from the I/O side is always safe)
template <typename F>
void relay(F &&fn)
{
    if (!g_relay) return;
    QMetaObject::invokeMethod(g_relay, std::forward<F>(fn), Qt::QueuedConnection);
}
} // namespace

// the stores that may run now, in the order they were made (the main thread, through the relay: after the waiters)
static void releaseRunnable()
{
    QMutexLocker l(&g_gateMutex);
    for (auto it = g_entries.begin(); it != g_entries.end(); ++it)
        if (it->second.held && canRun(it->first, it->second)) {
            it->second.held = false;
            it->second.io->release();
        }
}

// [i77b-618] r4: the answer of one look at a folder, to every store that waited for it (a pool thread)
static void resolveStores(const QList<quint64> &tickets, const QString &canon, bool there)
{
    {
        QMutexLocker l(&g_gateMutex);
        for (quint64 t : tickets) {
            const auto it = g_entries.find(t);
            if (it == g_entries.end()) continue;
            addKey(t, it->second, keyIn(canon, it->second.name));
            it->second.resolved = true;
            it->second.provisional = !there;
            if (it->second.held && canRun(t, it->second)) {   // (nothing before it: at once, also for drain())
                it->second.held = false;
                it->second.io->release();
            }
        }
    }
    relay([] { releaseRunnable(); });   // (a newer store of the same name may run now)
}

void PartStore::leaveGate()
{
    QList<GateWaiter> fire;
    {
        QMutexLocker l(&g_gateMutex);
        if (m_gateLeft) return;
        m_gateLeft = true;
        const auto it = g_entries.find(m_gateTicket);
        if (it != g_entries.end()) {
            for (const QString &k : std::as_const(it->second.keys)) {
                auto g = g_gates.find(k);
                if (g == g_gates.end()) continue;
                g->erase(std::remove(g->begin(), g->end(), m_gateTicket), g->end());
                if (g->empty()) g_gates.erase(g);
            }
            g_entries.erase(it);
        }
        for (int i = int(g_waiters.size()) - 1; i >= 0; --i) {
            g_waiters[i].waitFor.erase(m_gateTicket);
            if (g_waiters.at(i).waitFor.empty()) fire.prepend(g_waiters.takeAt(i));
        }
        g_firing += int(fire.size());
    }
    // [i77b-618] review: the next store of the file runs (its open first) only after the waiters that asked before it was
    // made (a delete of the old file must not remove the new store's file, nor fail on Windows because it is open): both
    // through the relay, in that order. Every release goes that way, so none overtakes waiters still on their way
    for (GateWaiter &w : fire)
        relay([ctx = w.ctx, guarded = w.guarded, fn = std::move(w.fn)] {
            if (!guarded || ctx) fn();
            QMutexLocker l(&g_gateMutex);
            --g_firing;
        });
    relay([] { releaseRunnable(); });
}

// [i77b-618] review r3: a store keyed while its folder was away (from the nearest folder there) looks again at its open (its
// own I/O thread), and joins the gate of its folder's real canonical path. A newer store of another spelling of that file
// that runs already is not stopped: the one window left (logged), see the header
void PartStore::rekeyIfAway()
{
    QString folder, name;
    {
        QMutexLocker l(&g_gateMutex);
        const auto it = g_entries.find(m_gateTicket);
        if (it == g_entries.end() || !it->second.provisional) return;
        folder = it->second.folder;
        name = it->second.name;
    }
    bool there = false;
    const QString canon = lookUpFolder(folder, &there);
    if (!there) return;   // (still away: a newer store of its name waits for its end, see canRun)
    {
        QMutexLocker l(&g_folderMutex);
        g_folders.insert(folder, canon);
    }
    const QString key = keyIn(canon, name);
    bool clash = false;
    {
        QMutexLocker l(&g_gateMutex);
        const auto it = g_entries.find(m_gateTicket);
        if (it == g_entries.end()) return;
        it->second.provisional = false;
        if (!it->second.keys.contains(key)) {
            const auto g = g_gates.constFind(key);
            if (g != g_gates.cend())
                for (quint64 o : *g) {
                    const auto oe = g_entries.find(o);
                    clash = clash || (oe != g_entries.end() && !oe->second.held);
                }
            addKey(m_gateTicket, it->second, key);
        }
    }
    relay([] { releaseRunnable(); });   // (its key is sure now: a newer store of its name may run, behind it if one file)
    if (clash)
        qWarning("octomx: part file %s: its folder came back under the path of another store of the same file, which runs already",
                 qUtf8Printable(userText(m_path)));
}

void PartStore::afterPathFree(const QString &path, QObject *ctx, std::function<void()> fn)
{
    if (!fn) return;
    {
        const QStringList keys = knownKeys(path);
        QMutexLocker l(&g_gateMutex);
        if (!g_entries.empty()) {
            GateWaiter w;
            for (const QString &k : keys)
                if (const auto g = g_gates.constFind(k); g != g_gates.cend()) w.waitFor.insert(g->begin(), g->end());
            if (!w.waitFor.empty()) {
                w.ctx = ctx;
                w.guarded = ctx != nullptr;
                w.fn = std::move(fn);
                g_waiters << w;
                return;
            }
        }
    }
    fn();
}

bool PartStore::pathBusy(const QString &path)
{
    {
        QMutexLocker l(&g_gateMutex);
        if (g_entries.empty()) return false;
    }
    const QStringList keys = knownKeys(path);
    QMutexLocker l(&g_gateMutex);
    for (const QString &k : keys)
        if (const auto g = g_gates.constFind(k); g != g_gates.cend() && !g->empty()) return true;
    return false;
}

#ifdef MX_PART_STORE_TEST_HOOKS
void PartStore::setTestPathLookMs(int ms)
{
    g_lookMs = ms;
}

QList<QThreadPool *> PartStore::testGatePools()
{
    QMutexLocker l(&g_gateMutex);
    QList<QThreadPool *> pools;
    for (const auto &e : g_entries)
        if (e.second.io) pools << e.second.io->pool();
    return pools;
}
#endif

template <typename F>
void PartStore::toOwner(F &&fn)
{
    IoQueue::post(this, [this, f = std::forward<F>(fn)]() mutable {
        if (!m_retired) f();
    });
}

void PartStore::retire(PartStore *s)
{
    if (!s) return;
    s->m_retired = true;   // its results are dropped from now on, as when it was deleted
    QObject::disconnect(s, nullptr, nullptr, nullptr);
    if (!s->m_shut) s->shutDown(Pending::Drop, false, nullptr, {});
    g_closing.insert(s);
    // behind everything it queued: the next store of the file may run, and the object goes on the main thread
    s->m_io.run([s] {
        s->leaveGate();
        relay([s] {
            g_closing.remove(s);
            delete s;
        });
    });
}

void PartStore::poolGone(QThreadPool *pool)
{
    if (!pool) return;
    // (under the gate's lock: no release of a held store meets it; an entry's queue is valid while the entry is there)
    QMutexLocker l(&g_gateMutex);
    for (auto &e : g_entries)
        if (e.second.io) e.second.io->replacePool(pool, QThreadPool::globalInstance());
}

bool PartStore::waitClosing(int timeoutMs)
{
    const QDeadlineTimer dl(qMax(0, timeoutMs));
    for (;;) {
        bool idle = true;
        for (PartStore *s : g_closing.values())
            if (!s->m_io.drain(int(qMax<qint64>(0, dl.remainingTime())))) idle = false;   // (held: false at once)
        // what waited for them, now: the quit's event loop may not turn again. First their own results (the writes', then
        // the close's: a kept record's claims), then the relay's: afterPathFree, the next store of a path let run (a held
        // store of the list runs only after it), the frees
        for (PartStore *s : g_closing.values()) QCoreApplication::sendPostedEvents(s, QEvent::MetaCall);
        if (g_relay) QCoreApplication::sendPostedEvents(g_relay, QEvent::MetaCall);
        if (g_closing.isEmpty() || dl.hasExpired()) break;
        if (idle) continue;   // (a store just let run, or one more step of a chain of them)
        QThread::msleep(5);
    }
    return g_closing.isEmpty();
}

PartStore::PartStore(QThreadPool *pool, const QString &path, qint64 size, bool preallocate, QObject *parent)
    : Store(parent), m_path(path), m_size(size), m_prealloc(preallocate), m_io(pool), m_sh(std::make_shared<Shared>())
{
    m_sh->path = path;
    if (!g_relay) g_relay = new QObject;   // (the main thread: stores are made there)
    {   // [i77b-618] the path gate: behind the stores of this file that are still there (or finishing); no look at the disk
        const QFileInfo fi(path);   // (a string)
        const QString folder = fi.absolutePath(), name = fi.fileName();
        const QString cached = cachedFolder(folder);
        bool look = false, waits = false;
        {
            QMutexLocker l(&g_gateMutex);
            m_gateTicket = ++g_tickets;
            GateEntry &e = g_entries[m_gateTicket];
            e.io = &m_io;
            e.folder = folder;
            e.name = name;
            e.nameKey = pathKey(name);
            addKey(m_gateTicket, e, pathKey(fi.absoluteFilePath()));
            if (!cached.isEmpty()) {
                addKey(m_gateTicket, e, keyIn(cached, name));
                e.resolved = true;
            } else {
                look = true;
            }
            for (const QString &k : std::as_const(e.keys)) waits = waits || g_gates.value(k).size() > 1;
            if (!canRun(m_gateTicket, e)) {
                e.held = true;
                m_io.hold();
            }
        }
        if (waits)
            qInfo("octomx: part file %s: its new store waits until the earlier one has finished", qUtf8Printable(userText(path)));
        if (look) {   // its folder's canonical path, on a pool thread (the store waits for it, the window does not)
            // [i77b-618] r4: one look per folder: the stores made while it runs (a cold start: every download in the one
            // incomplete folder) wait for its answer instead of taking a thread of the pool each
            QString canonNow;
            bool start = false;
            {
                QMutexLocker l(&g_folderMutex);
                canonNow = g_folders.value(folder);   // (cached since the look above)
                if (canonNow.isEmpty()) {
                    auto w = g_looking.find(folder);
                    start = w == g_looking.end();
                    if (start) g_looking.insert(folder, {m_gateTicket});
                    else w->append(m_gateTicket);
                }
            }
            if (!canonNow.isEmpty())
                resolveStores({m_gateTicket}, canonNow, true);
            else if (start)
                pool->start([folder] {
                    bool there = false;
                    const QString canon = lookUpFolder(folder, &there);
                    QList<quint64> tickets;
                    {
                        QMutexLocker l(&g_folderMutex);
                        if (there) g_folders.insert(folder, canon);
                        tickets = g_looking.take(folder);
                    }
                    resolveStores(tickets, canon, there);
                });
        }
    }
    // [safe-1] a sync at most kSyncMs after the first byte that is not synced yet
    m_syncTimer.setSingleShot(true);
    m_syncTimer.setInterval(kSyncMs);
    connect(&m_syncTimer, &QTimer::timeout, this, &PartStore::flushToDisk);
}

PartStore::~PartStore()
{
    // [safe-1] what is still queued now is claimed by no record (the record only claims what was
    // synced): it is dropped instead of being written; the task that runs is waited for, so no pool
    // thread touches the file or this object afterwards (a hung disk: a last resort of 2 minutes).
    // [i77b-618] a store let go of by retire() comes here with its queue done: nothing waits
    m_syncTimer.stop();
    m_io.discardPending();
    m_io.drain(120000);
    {
        QMutexLocker l(&m_sh->mutex);
        m_sh->file.reset();
        m_sh->shut = true;
    }
    leaveGate();
}

namespace {
// [i77b-618] r5: the part files of this session's downloads whose records claim bytes, by their folder (pathKey)
QMutex g_claimMutex;
QHash<QString, QSet<QString>> g_claims;

QString claimFolderKey(const QString &path) { return pathKey(QFileInfo(path).absolutePath()); }

// (its I/O thread) another part file of this session that claims bytes is there in the folder of `path`, not empty: the
// folder is the one the downloads' data was written in
// [partfix-618] (its I/O thread) the folder is there on the drive noted for it: the same root, and the same identity (one
// kind: mx::compareIdentities) or none on either side (a network share is told by its root alone). Nothing noted: false
bool onItsDrive(const QString &noted, const QString &rootNow)
{
    if (noted.isEmpty() || rootNow.isEmpty() || mx::normalizedRoot(noted) != mx::normalizedRoot(rootNow)) return false;
    if (mx::volumeIdentityOf(noted).isEmpty() && mx::volumeIdentityOf(rootNow).isEmpty()) return true;
    return mx::compareIdentities(noted, rootNow) == mx::IdentityMatch::Same;
}

bool folderProven(const QString &path)
{
    QStringList others;
    {
        QMutexLocker l(&g_claimMutex);
        const QString self = pathKey(path);
        for (const QString &p : g_claims.value(claimFolderKey(path)))
            if (pathKey(p) != self) others << p;
    }
    for (const QString &p : std::as_const(others)) {
        const QFileInfo f(p);
        if (f.isFile() && f.size() > 0) return true;
    }
    return false;
}

// (its I/O thread) the folder the finished file goes to is away from the drive noted for it: there on another drive (a
// mount point without its drive), or not there while the nearest folder above it that is there is not on that drive
// (nothing of that drive is there: it is not mounted). Not there on its own drive (the user deleted it): made again
bool targetAwayNow(const QString &dir, const QString &noted)
{
    if (noted.isEmpty()) return false;
    if (QFileInfo(dir).isDir()) {
        const QString now = mx::storageRootOf(dir + QStringLiteral("/."));
        // [partfix-618] there at the noted root with an identity of another kind or one not read: it cannot be told, the
        // rule before the stricter one (the folder is there: the file goes there)
        if (mx::normalizedRoot(noted) == mx::normalizedRoot(now) && mx::compareIdentities(noted, now) == mx::IdentityMatch::CannotTell)
            return false;
        return mx::notedDriveGone(noted, now);
    }
    QString top = pathKey(mx::normalizedRoot(noted));   // ("/mnt/disk", "e:/", "//server/share")
    if (!top.endsWith(QLatin1Char('/'))) top += QLatin1Char('/');
    QString up = QDir::cleanPath(dir);
    for (int i = 0; i < 256; ++i) {
        const QString parent = QFileInfo(up).absolutePath();
        if (parent == up) return true;
        up = parent;
        const QString k = pathKey(up);
        if (!(k.endsWith(QLatin1Char('/')) ? k : k + QLatin1Char('/')).startsWith(top)) return true;   // above the noted root
        if (QFileInfo(up).isDir()) return mx::notedDriveGone(noted, mx::storageRootOf(QDir(up).filePath(QStringLiteral("."))));
    }
    return true;
}
} // namespace

void PartStore::noteClaims(const QString &path, bool claims)
{
    if (path.isEmpty()) return;
    const QString folder = claimFolderKey(path), p = QDir::cleanPath(path);
    QMutexLocker l(&g_claimMutex);
    if (claims) {
        g_claims[folder].insert(p);
        return;
    }
    const auto it = g_claims.find(folder);
    if (it == g_claims.end()) return;
    it->remove(p);
    if (it->isEmpty()) g_claims.erase(it);
}

bool PartStore::folderClaimed(const QString &dir)
{
    QMutexLocker l(&g_claimMutex);
    return g_claims.contains(pathKey(dir));
}

void PartStore::setTargetFolder(const QString &dir, const QString &drive)
{
    m_targetDir = dir.isEmpty() ? QString() : QDir::cleanPath(dir);
    m_targetDrive = drive;
}

void PartStore::open()
{
    auto sh = m_sh;
    const qint64 size = m_size;
    const bool prealloc = m_prealloc;
    const RangeSet claimed = m_have;   // [safe-1] what the stored record says is on the disk
    const QString noted = m_notedDrive;
    const bool taken = m_recheckOnOpen;   // [i77b-618] r5: the user's say (Download::takeHeldAt)
    const QString targetDir = m_targetDrive.isEmpty() ? m_targetDir : QString();   // [i77b-618] r5: its drive to be noted
    m_io.run([this, sh, size, prealloc, claimed, noted, taken, targetDir] {
        testHold(QStringLiteral("open"), nullptr);
        rekeyIfAway();   // [i77b-618] review r3
        QString err;
        bool ok = true, full = false;
        RangeSet lost;
        QString away;   // [btaway-618]
        bool unproven = false;   // [i77b-618] r5: held in a folder that is there (no other part file proves it)
        bool gone = false;       // [partfix-618] its part file is not there in its folder on its noted drive
        QString drive;  // [btaway-618] the drive its data is on now, to be noted
        bool otherDrive = false;   // [btaway-618] its file is there, on another drive than the one noted
        {
            QMutexLocker l(&sh->mutex);
            if (sh->shut) return;   // [i77b-618] closed before its turn came: the file is not made
            const QString dir = QFileInfo(sh->path).absolutePath();
            // [btaway-618] data on record and its folder not there (a drive not mounted, a share that does not answer),
            // or there on another drive than the one its data was written on and without the file (the mount point of a
            // drive not mounted, a folder made again there, another stick at the same letter): nothing is made at that
            // place and no claim is dropped; it waits for the folder (Download::createPartStore). A folder that is there,
            // on its drive (or with none noted), without the file (deleted) is as before: the claims go, it is downloaded
            // again
            const bool dirThere = sh->file || QFileInfo(dir).isDir();
            const QFileInfo file(sh->path);
            const bool fileThere = file.isFile() && file.size() > 0;
            // [btaway-618] round 6 (the stricter rule): its noted drive away holds it also when a file is there at that path
            // on another drive (the mount point's own folder, a copy): no second copy that goes its own way. A drive whose
            // identity cannot be read now is not taken for another one when the file is there. The way out: Change
            // Destination (Download::takeHeldAt)
            const QString rootNow = dirThere && !noted.isEmpty() ? mx::storageRootOf(dir + QStringLiteral("/.")) : QString();
            // [i77b-618] r5: nor one read in another kind than the one noted ("fsid:" against "uuid:": a sandbox, udev late):
            // identities are compared only between like kinds (mx::compareIdentities); the note is written again in the
            // kind read now (driveNoted)
            const bool idUnread = fileThere && !mx::volumeIdentityOf(noted).isEmpty()
                                  && mx::compareIdentities(noted, rootNow) == mx::IdentityMatch::CannotTell
                                  && mx::normalizedRoot(noted) == mx::normalizedRoot(rootNow);
            // [i77b-618] r5 (the update test's data loss, 6.17 -> 6.18): a record of 6.17 has no drive noted, and a folder
            // made again at the place of a drive not mounted (the stream service made <incomplete> at every start) is "a
            // folder that is there": the claims went. Now a part file that is not there in a folder that is there is taken
            // for deleted only when another part file of this session that claims bytes is there in that folder (the
            // folder is the one the data was written in); else it waits as for a folder not there. A take by the user
            // (Change Destination) does not wait: what is not there starts from nothing
            const bool notThere = dirThere && !sh->file && !claimed.isEmpty() && !taken && !file.exists();
            // [partfix-618] its folder there on the drive noted for it (the same identity, or a drive told by its root alone,
            // a network share): its part file is gone (the user, a cleaner, an antivirus), not away: it starts again from
            // nothing, as 6.17 did (no wait). Another identity, one that cannot be told, or none noted (a record of 6.17):
            // as round 5 (it waits unless another part file of this session proves the folder)
            gone = notThere && onItsDrive(noted, rootNow);
            unproven = notThere && !gone && !folderProven(sh->path);
            // [i77b-618] r5: a download with its drive noted waits for its folder also with nothing claimed (nothing is
            // made at the place of a drive not mounted)
            const bool hold = !sh->file && (!claimed.isEmpty() || !noted.isEmpty())
                              && (!dirThere || unproven
                                  || (!claimed.isEmpty() && !noted.isEmpty() && mx::notedDriveGone(noted, rootNow) && !idUnread));
            if (hold) {
                away = dir;
            } else if (!sh->file) {
                // [safe-1] a record that claims more than the file holds (the file is missing, shorter,
                // or was replaced): those claims are dropped before anything trusts them
                const qint64 onDisk = QFileInfo::exists(sh->path) ? QFileInfo(sh->path).size() : 0;
                if (!claimed.isEmpty() && claimed.last() > onDisk) lost = claimed.intersected(onDisk, kUnknownEnd);
                QDir().mkpath(QFileInfo(sh->path).absolutePath());
                auto f = std::make_unique<QFile>(sh->path);
                if (!f->open(QIODevice::ReadWrite | QIODevice::Unbuffered)) {
                    ok = false;
                    err = f->errorString();
                } else {
                    if (prealloc && size > 0 && f->size() < size && !f->resize(size)) {
                        ok = false;
                        full = looksLikeDiskFull(sh->path, size - f->size());
                        err = full ? MX_TR("Disk full") : f->errorString();
                    }
                    sh->file = std::move(f);
                    // [btaway-618] its drive, noted when it holds the data on record or none yet (a new download), not
                    // when its claims go. [i77b-618] r5: a record of 6.17 (none noted) at its first open with its file
                    // there and of the size its claims need; a take: the folder the user chose
                    if (claimed.isEmpty() || taken || (fileThere && lost.isEmpty())) {
                        const QString root = mx::storageRootOf(dir + QStringLiteral("/."));
                        if (!root.isEmpty() && root != noted) drive = root;
                        otherDrive = fileThere && !claimed.isEmpty() && !noted.isEmpty() && !root.isEmpty()
                                     && (mx::normalizedRoot(root) != mx::normalizedRoot(noted)
                                         || mx::volumeIdentityOf(root) != mx::volumeIdentityOf(noted));
                    }
                }
            }
        }
        if (!away.isEmpty()) {
            IoQueue::post(this, [this, away, unproven] {
                if (m_folderAway) return;
                m_folderAway = true;
                if (unproven)
                    qWarning("octomx: part file %s is not in its folder, and no other partial file of this session is there: it waits "
                             "(an empty folder at the place of a drive not mounted is no proof that it was deleted)",
                             qUtf8Printable(userText(m_path)));
                emit folderAwayNow(away);
            });
            return;
        }
        QString targetDrive;   // [i77b-618] r5: the drive of the folder its finished file goes to, while it is there
        if (ok && !targetDir.isEmpty() && QFileInfo(targetDir).isDir()) targetDrive = mx::storageRootOf(targetDir + QStringLiteral("/."));
        IoQueue::post(this, [this, drive, ok, otherDrive, targetDir, targetDrive] {
            // [btaway-618] before the new drive is noted
            if (ok && (std::exchange(m_recheckOnOpen, false) || otherDrive)) {
                recheckAllUnits();
                publishVerified();   // [i77b-618] r5: offered again (what is verified from now on)
            }
            if (!targetDrive.isEmpty() && targetDir == m_targetDir && m_targetDrive.isEmpty()) {   // [i77b-618] r5
                m_targetDrive = targetDrive;
                emit targetDriveNoted(targetDir, targetDrive);
            }
            if (ok && !drive.isEmpty()) {   // [btaway-618]
                m_notedDrive = drive;
                emit driveNoted(drive);
            }
            if (std::exchange(m_folderAway, false)) {
                emit folderBack();
                verifyHeldUnits();   // [i77b-618] r5: what came to be checked while it waited
            }
        });
        if (!lost.isEmpty()) IoQueue::post(this, [this, lost, gone] { onShortFile(lost, gone); });
        IoQueue::post(this, [this] { m_openChecked = true; });   // [slsk-1]
        if (!ok) IoQueue::post(this, [this, err, full] { m_error = true; emit storeError(err, full); });
    });
}

void PartStore::onShortFile(const RangeSet &lost, bool gone)
{
    if (gone)   // [partfix-618]
        qWarning("octomx: part file %s is gone (its folder is there, on its drive): it starts again, %lld bytes are downloaded again",
                 qUtf8Printable(userText(m_path)), lost.total());
    else
        qWarning("octomx: part file %s holds less than its record claims: %lld bytes are downloaded again", qUtf8Printable(userText(m_path)),
             lost.total());
    m_have.remove(lost);
    m_durable.remove(lost);
    m_synced.remove(lost);
    m_verified.remove(lost);
    publishVerified();
    emit changed();
}

void PartStore::setSize(qint64 size)
{
    if (size < 0 || size == m_size) return;
    m_size = size;
    m_have.remove(size, kUnknownEnd);
    m_durable.remove(size, kUnknownEnd);
    m_synced.remove(size, kUnknownEnd);
    m_verified.remove(size, kUnknownEnd);
    publishVerified();
    emit changed();
}

void PartStore::restore(const RangeSet &held, const RangeSet &verified)
{
    const qint64 end = m_size >= 0 ? m_size : kUnknownEnd;
    m_verified = verified.intersected(0, end);
    m_have = held.intersected(0, end);
    m_have.add(m_verified);
    m_durable = m_have;
    m_synced = m_have;   // [safe-1] a record only ever claimed synced bytes
    publishVerified();
}

void PartStore::restoreWritten(const RangeSet &held, const RangeSet &verified)
{
    const qint64 end = m_size >= 0 ? m_size : kUnknownEnd;
    const RangeSet h = held.intersected(0, end);
    if (h.isEmpty() || m_shut) return;
    m_have.add(h);
    m_durable.add(h);
    m_verified.add(verified.intersected(0, end).intersected(h));
    RangeSet uns = h;
    uns.remove(m_synced);
    m_unsynced.add(uns);
    m_unsyncedBytes += uns.total();
    if (!m_unsynced.isEmpty() && !m_syncTimer.isActive()) m_syncTimer.start();
    publishVerified();
    emit changed();
}

void PartStore::dropWritten(const RangeSet &r)
{
    RangeSet lost = r;
    lost.remove(m_synced);   // what this store's own record claims stays
    if (lost.isEmpty()) return;
    m_have.remove(lost);
    m_durable.remove(lost);
    m_verified.remove(lost);
    m_unsynced.remove(lost);
    m_unsyncedBytes = m_unsynced.total();
    qWarning("octomx: part file %s: the closing of its earlier store did not reach the disk: %lld bytes are downloaded again",
             qUtf8Printable(userText(m_path)), lost.total());
    publishVerified();
    emit changed();
}

void PartStore::confirmWritten(const RangeSet &r)
{
    const qint64 before = m_synced.total();
    m_synced.add(r.intersected(m_durable));
    if (m_synced.total() != before) emit changed();
}

namespace {
struct Given {
    QPointer<PartStore> to;
    RangeSet given;
};
QHash<quint64, QList<Given>> g_given;   // main thread: closing -> the stores given its written bytes
} // namespace

void PartStore::noteGiven(quint64 closeOf, PartStore *to, const RangeSet &given)
{
    if (closeOf == 0 || !to || given.isEmpty()) return;
    g_given[closeOf] << Given{to, given};
}

void PartStore::earlierCloseDone(quint64 closeOf, const Closed &closed)
{
    for (const Given &g : g_given.take(closeOf)) {
        if (!g.to) continue;
        // what it was given and that closing does not say is on the disk: its sync failed, or a sync of it failed before
        RangeSet lost = g.given;
        lost.remove(closed.held);   // what the syncs of that store covered stays
        g.to->dropWritten(lost);
        if (!closed.failed) g.to->confirmWritten(closed.held);
    }
}

RangeSet PartStore::persistable() const
{
    return m_synced.intersected(m_have);
}

RangeSet PartStore::persistableVerified() const
{
    return m_synced.intersected(m_verified);
}

RangeSet PartStore::written() const
{
    RangeSet r = m_durable.intersected(m_have);
    r.add(m_verified);
    return r;
}

qint64 PartStore::unsyncedBytes() const
{
    RangeSet r = m_have;
    r.remove(m_synced);
    return r.total();
}

void PartStore::flushToDisk()
{
    m_syncTimer.stop();
    if (m_unsynced.isEmpty() || m_closed) return;
    const RangeSet covered = m_unsynced;
    m_unsynced.clear();
    m_unsyncedBytes = 0;
    ++m_syncsInFlight;
    auto sh = m_sh;
    m_io.run([this, sh, covered] {
        bool ok = false;
        {
            QMutexLocker l(&sh->mutex);
            if (sh->file) {
                testHold(QStringLiteral("sync"), nullptr);   // [i77b-618]
                ok = syncPart(*sh->file, false);
                if (ok) durable::noteSynced(sh->path);
            }
        }
        IoQueue::post(this, [this, covered, ok] { onSynced(covered, ok); });
    });
}

void PartStore::onSynced(const RangeSet &covered, bool ok)
{
    m_syncsInFlight = qMax(0, m_syncsInFlight - 1);
    ++m_syncs;
    if (ok) {
        // the writes queued before the sync were all done before it (one queue, in order), and their
        // results came back first: what is durable of them is on the disk now
        const qint64 before = m_synced.total();
        m_synced.add(covered.intersected(m_durable));
        if (m_synced.total() != before) emit changed();   // the record may claim more now: store it soon
        return;
    }
    if (m_closed) {
        // [i77b-618] a closing that writes and syncs claims what was written: not what this sync was to make durable (on
        // Linux a failed fsync may drop the pages, and the closing's fsync then succeeds)
        if (m_shut) m_syncFailed.add(covered);
        return;
    }
    m_have.remove(covered);
    m_durable.remove(covered);
    if (!m_verified.intersected(covered).isEmpty()) {   // [i77b-618] review r3: verified within held (a unit checked before its sync failed)
        m_verified.remove(covered);
        publishVerified();
    }
    heldCheck("a sync that failed");
    if (!m_error) {
        m_error = true;
        emit storeError(MX_TR("cannot write the part file to the disk"), looksLikeDiskFull(m_path, 1));
    }
}

// [i77b-618] review r3: a new store runs nothing before the look at its folder (a pool thread) has given its key: a caller
// that waits for its queue waits for that as well (bounded); held behind an earlier store: false at once, as before
bool PartStore::drain(int timeoutMs)
{
    QDeadlineTimer dl(timeoutMs);
    for (;;) {
        {
            QMutexLocker l(&g_gateMutex);
            const auto it = g_entries.find(m_gateTicket);
            if (it == g_entries.end() || it->second.resolved) break;
        }
        if (dl.hasExpired()) return false;
        QThread::msleep(2);
    }
    return m_io.drain(dl.isForever() ? -1 : int(qMax<qint64>(0, dl.remainingTime())));
}

bool PartStore::syncNow(int timeoutMs)
{
    flushToDisk();
    const bool drained = drain(timeoutMs);
    QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);   // the results of what ran
    return drained && m_syncsInFlight == 0 && (m_closed || m_unsynced.isEmpty());   // closed: moved or dropped, nothing to claim
}

bool PartStore::readMoveMarker(const QString &partPath, QString *target, QString *tempCopy)
{
    QFile m(moveMarkerPath(partPath));
    if (!m.open(QIODevice::ReadOnly)) return false;
    const QStringList l = QString::fromUtf8(m.read(64 * 1024)).split(QLatin1Char('\n'));
    if (target) *target = l.value(0).trimmed();
    if (tempCopy) *tempCopy = l.value(1).trimmed();
    return true;
}

void PartStore::setEd2kParts(const QList<QByteArray> &parts)
{
    m_scheme = Ed2kParts;
    m_unit = Ed2kPart;
    m_hashes = parts;
    verifyHeldUnits();
}

void PartStore::setTthLeaves(qint64 unit, const QList<QByteArray> &leaves)
{
    if (m_scheme == Ed2kParts) return;   // keep the preferred scheme
    m_scheme = TthLeaves;
    m_unit = unit;
    m_hashes = leaves;
    verifyHeldUnits();
}

void PartStore::clearUnits()
{
    m_scheme = NoUnits;
    m_unit = Ed2kPart;
    m_hashes.clear();
    m_verifying.clear();
    ++m_unitsGen;          // results of checks in flight are ignored
    m_have.add(m_verified);
    m_verified = RangeSet();
    publishVerified();
    emit changed();
}

bool PartStore::fullyHeld() const { return m_size >= 0 && m_have.contains(0, m_size); }
bool PartStore::fullyVerified() const { return m_size >= 0 && m_verified.contains(0, m_size); }

void PartStore::verifyHeldUnits()
{
    if (m_size <= 0 || m_scheme == NoUnits) return;
    checkUnitsIn(0, m_size);
}

void PartStore::discardUnverified()
{
    m_have = m_verified;
    m_durable = m_durable.intersected(m_verified);
    m_synced = m_synced.intersected(m_verified);
    m_unsynced = m_unsynced.intersected(m_verified);
    heldCheck("the drop of what is not verified");
    emit changed();
}

void PartStore::markAllVerified()
{
    if (m_size < 0) return;
    m_verified.add(0, m_size);
    m_have.add(0, m_size);
    m_durable.add(0, m_size);   // [safe-1] the whole-file check synced the file before reading it
    m_synced.add(0, m_size);
    publishVerified();
    emit changed();
}

RangeSet PartStore::fetchTarget() const
{
    if (m_size < 0) return RangeSet(m_have.runEnd(0), kUnknownEnd);
    RangeSet t = m_have.complement(0, m_size);
    t.remove(m_frozen);   // [aich-616]
    return t;
}

Range PartStore::unitAt(qint64 pos) const
{
    const qint64 u = (m_scheme == NoUnits || m_unit <= 0) ? Ed2kPart : m_unit;
    const qint64 s = (pos / u) * u;
    qint64 e = s + u;
    if (m_size >= 0) e = qMin(e, m_size);
    return Range(s, qMax(e, s));
}

bool PartStore::canVerifyUnit(qint64 pos) const
{
    if (m_scheme == NoUnits || m_size <= 0) return false;
    return int(pos / m_unit) < m_hashes.size();
}

RangeSet PartStore::deliver(qint64 off, const QByteArray &bytes)
{
    RangeSet accepted;
    if (m_error || m_closed || bytes.isEmpty() || off < 0) return accepted;
    qint64 end = off + bytes.size();
    if (m_size >= 0) end = qMin(end, m_size);
    if (end <= off) return accepted;
    RangeSet need = m_have.complement(off, end);
    for (qint64 v : std::as_const(m_verifying)) need.remove(unitAt(v).first, unitAt(v).second);
    need.remove(m_frozen);   // [aich-616] its bytes stay as the check read them
    if (need.isEmpty()) return accepted;
    auto sh = m_sh;
    for (const Range &r : need.ranges()) {
        const QByteArray slice = bytes.mid(int(r.first - off), int(r.second - r.first));
        m_have.add(r.first, r.second);
        accepted.add(r.first, r.second);
        m_unsynced.add(r.first, r.second);   // [safe-1]
        m_unsyncedBytes += slice.size();
        m_pendingWrite += slice.size();
        const qint64 o = r.first;
        m_io.run([this, sh, o, slice] {
            bool ok = false, full = false;
            QString err;
            {
                QMutexLocker l(&sh->mutex);
                if (sh->file) {   // [safe-1] through the test seams (slow disk, power cut journal)
                    ok = durable::journalWrite(*sh->file, sh->path, o, slice) == slice.size();
                    if (!ok) err = sh->file->errorString();
                } else {
                    err = sh->file ? sh->file->errorString() : MX_TR("part file not open");
                }
            }
            if (!ok) {
                full = looksLikeDiskFull(sh->path, slice.size());
                if (full) err = MX_TR("Disk full");
            }
            const qint64 n = slice.size();
            IoQueue::post(this, [this, o, n, ok, err, full] { onWritten(o, n, ok, err, full); });
        });
    }
    // [safe-1] the sync schedule (a unit verified meanwhile is claimed once its bytes are synced)
    if (m_unsyncedBytes >= kSyncBytes) flushToDisk();
    else if (!m_unsynced.isEmpty() && !m_syncTimer.isActive()) m_syncTimer.start();
    for (const Range &r : accepted.ranges()) checkUnitsIn(r.first, r.second);
    return accepted;
}

void PartStore::onWritten(qint64 off, qint64 n, bool ok, const QString &err, bool diskFull)
{
    m_pendingWrite = qMax<qint64>(0, m_pendingWrite - n);
    if (ok) {
        if (m_have.contains(off, off + n)) m_durable.add(off, off + n);
        return;
    }
    m_have.remove(off, off + n);
    m_durable.remove(off, off + n);
    m_synced.remove(off, off + n);
    if (!m_verified.intersected(off, off + n).isEmpty()) {   // [i77b-618] r4: verified within held
        m_verified.remove(off, off + n);
        publishVerified();
    }
    heldCheck("a write that failed");
    if (!m_error) {
        m_error = true;
        emit storeError(err, diskFull);
    }
}

void PartStore::checkUnitsIn(qint64 start, qint64 end)
{
    // [i77b-618] r5: not while it waits for its folder (its file cannot be read: the hash set that came then stopped the
    // store, and it stayed stopped when the folder was back); checked when it is back (folderBack)
    if (m_scheme == NoUnits || m_size <= 0 || m_folderAway) return;
    qint64 pos = (start / m_unit) * m_unit;
    for (; pos < end && pos < m_size; pos += m_unit) {
        const Range u = unitAt(pos);
        if (m_verifying.contains(u.first) || m_verified.contains(u.first, u.second)) continue;
        if (!m_have.contains(u.first, u.second)) continue;
        if (!canVerifyUnit(u.first)) continue;
        queueVerify(u.first, u.second);
    }
}

namespace {
// [btaway-618] the system's reason for a failed read or seek; empty when there is none (a short read: QFile would say
// "Unknown error", which tells the user nothing)
QString fileError(const QFile &f)
{
    return f.error() == QFileDevice::NoError || f.error() == QFileDevice::UnspecifiedError ? QString() : f.errorString();
}

// [btaway-618] tests (MX_TEST_HOOKS builds only): MX_TEST_PART_READ_FAIL="<unit>:<token>[:<ms>]" ("any" for every unit):
// the read of that unit fails once per value, after <ms> (the test changes the disk meanwhile)
bool readFailsForTests(int idx)
{
#ifdef MX_TEST_HOOKS
    static QMutex mutex;
    static QSet<QByteArray> used;
    const QByteArray seam = qgetenv("MX_TEST_PART_READ_FAIL");
    if (seam.isEmpty()) return false;
    const QList<QByteArray> parts = seam.split(':');
    {
        QMutexLocker l(&mutex);
        if ((parts.value(0) != "any" && parts.value(0).toInt() != idx) || used.contains(seam)) return false;
        used.insert(seam);
    }
    if (parts.value(2).toInt() > 0) QThread::msleep(parts.value(2).toULong());
    return true;
#else
    Q_UNUSED(idx);
    return false;
#endif
}
} // namespace

void PartStore::queueVerify(qint64 s, qint64 e)
{
    m_verifying.insert(s);
    const int idx = int(s / m_unit);
    const QByteArray expect = m_hashes.value(idx);
    const Scheme scheme = m_scheme;
    const quint64 gen = m_unitsGen;
    auto sh = m_sh;
    const QString noted = m_notedDrive;
    m_io.run([this, sh, s, e, expect, scheme, gen, idx, noted] {
        bool ok = false;
        bool readable = false;   // [btaway-618] the bytes were read: only then does a hash that differs say anything
        bool gone = false;       // [btaway-618] review r3: and the file, its folder or its drive is not there
        QString err;
        {
            QMutexLocker l(&sh->mutex);
            if (!sh->file) {
                QFile f(sh->path);   // the system's reason (no file, no folder, no permission)
                err = f.open(QIODevice::ReadOnly) ? QString() : f.errorString();
            } else if (!sh->file->seek(s)) {
                err = fileError(*sh->file);
            } else {
                std::unique_ptr<hash::Hasher> h;
                if (scheme == Ed2kParts) h = std::make_unique<hash::Md4>();
                else h = std::make_unique<hash::TigerTree>();
                qint64 left = e - s;
                bool readOk = true;
                while (left > 0) {
                    const QByteArray b = sh->file->read(qMin<qint64>(left, 1 << 20));
                    if (b.isEmpty()) { readOk = false; break; }
                    h->update(b);
                    left -= b.size();
                }
                if (readOk && readFailsForTests(idx)) readOk = false;
                readable = readOk;
                if (!readOk) err = fileError(*sh->file);
                ok = readOk && h->finish() == expect;
            }
            // [btaway-618] a read that failed: is the part file still there (its file, its folder, its drive)? Not there: a
            // drive pulled, a share gone, the file deleted; there: damage of the disk (a bad sector, a file cut short by
            // another program)
            if (!readable) {
                const QFileInfo fi(sh->path);
                const QString dir = fi.absolutePath();
                gone = !sh->file || !fi.exists() || !QFileInfo::exists(dir)
                       || (!noted.isEmpty() && mx::notedDriveGone(noted, mx::storageRootOf(dir + QStringLiteral("/."))));
            }
        }
        if (!readable && !gone) {
            // [btaway-618] the part file is there and a unit of it cannot be read: damage of the disk, as before 6.18: its
            // bytes are fetched again (the write over a bad sector heals it), nobody is blamed, the download goes on (a
            // stop here would come back at every Resume: the claim stays, the same unit is read again)
            IoQueue::post(this, [this, s, e, gen, err] {
                if (gen != m_unitsGen) return;
                m_verifying.remove(s);
                m_recheck.remove(s);
                if (m_closed || m_error) return;
                qWarning("octomx: part file %s: bytes %lld-%lld cannot be read (%s): they are downloaded again", qUtf8Printable(userText(m_path)),
                         s, e, err.isEmpty() ? "it reads short" : qUtf8Printable(err));
                recheckResult(s, e, false);
            });
            return;
        }
        if (!readable) {
            // [btaway-618] a unit that cannot be read because the part file is not there (a drive pulled, a share gone, the
            // file deleted) is not a unit that failed: its bytes stay claimed, nobody is blamed; the store stops (as for a
            // write that fails) and the user sees the system's reason, or "Cannot read the downloaded file"
            IoQueue::post(this, [this, s, gen, err] {
                if (gen != m_unitsGen) return;
                m_verifying.remove(s);
                if (m_closed || m_error) return;
                if (m_folderAway) return;   // [i77b-618] r5: asked before its open found the folder away: checked when it is back
                m_error = true;
                emit storeError(err.isEmpty() ? MX_TR("Cannot read the downloaded file") : err, false);
            });
            return;
        }
        IoQueue::post(this, [this, s, e, ok, gen] { onVerified(s, e, ok, gen); });
    });
}

void PartStore::onVerified(qint64 s, qint64 e, bool ok, quint64 gen)
{
    if (gen != m_unitsGen) return;   // the unit scheme changed meanwhile
    m_verifying.remove(s);
    if (ok && !m_have.contains(s, e)) {
        // [i77b-618] review r3: its bytes were taken away while the check waited (dropWritten: the closing sync of the store
        // before failed): it read them from the system's cache, not from the disk. Nothing is verified; fetched again
        m_recheck.remove(s);
        emit changed();
        return;
    }
    if (ok) {
        m_verified.add(s, e);
        publishVerified();
        // [safe-1] a verified unit of 1 MiB or more is synced now, so the record can claim it at once
        if (e - s >= (qint64(1) << 20) && m_unsynced.intersects(s, e)) flushToDisk();
        emit unitVerified(s, e);
    } else if (m_recheck.remove(s)) {   // [btaway-618] checked again (recheckAllUnits): fetched again, nobody is blamed
        recheckResult(s, e, false);
        return;
    } else {
        m_have.remove(s, e);
        m_durable.remove(s, e);
        m_synced.remove(s, e);
        if (!m_verified.intersected(s, e).isEmpty()) {   // [i77b-618] r4: verified within held (the crash test's lying disk:
            m_verified.remove(s, e);                     // a range on record as verified whose check now fails)
            publishVerified();
        }
        heldCheck("a unit that failed");
        emit unitFailed(s, e);
    }
    m_recheck.remove(s);
    emit changed();
}

// [btaway-618] its file is on another drive than the one its data was written on (a drive mounted over the noted place, a
// copy on another disk at the same place): what the record claims may be another file's bytes. The claims stay, the marks
// "verified" go: each complete unit is read and hashed again before it counts; one whose hash differs is fetched again,
// nobody is blamed (as in Verify File). Without unit hashes nothing can be checked now (the whole file is, at the end)
void PartStore::recheckAllUnits()
{
    if (m_scheme == NoUnits || m_size <= 0 || m_verified.isEmpty()) return;
    qWarning("octomx: part file %s is on another drive than its data was written on: its %lld verified bytes are checked again",
             qUtf8Printable(userText(m_path)), m_verified.total());
    for (const Range &r : m_verified.ranges())
        for (qint64 pos = (r.first / m_unit) * m_unit; pos < r.second && pos < m_size; pos += m_unit) m_recheck.insert(unitAt(pos).first);
    m_verified = RangeSet();
    publishVerified();
    checkUnitsIn(0, m_size);
    emit changed();
}

void PartStore::setRecheckOnOpen(bool on)
{
    m_recheckOnOpen = on;
    publishVerified();   // [i77b-618] r5: no reader takes what it had verified before the open there checked it again
}

void PartStore::clearVerified(Shared &sh)
{
    QMutexLocker l(&sh.state);
    sh.verified.clear();
}

void PartStore::setPath(Shared &sh, const QString &path)
{
    QMutexLocker l(&sh.state);
    sh.path = path;
}

// [i77b-618] review r3: what is verified is held, at every change (MX_TEST_HOOKS builds: the tests stop at the first break)
void PartStore::heldCheck(const char *where) const
{
    RangeSet v = m_verified;
    v.remove(m_have);
    if (v.isEmpty()) return;
    // [i77b-618] r4: the abort only when a test asks for it (MX_TEST_HOLDS_ABORT=1: the engine's ctest entries); a build
    // from source has the test hooks too, and the guards keep such bytes from being finished or claimed: one line, go on
#ifdef MX_PART_STORE_TEST_HOOKS
    static const bool abort = qEnvironmentVariableIntValue("MX_TEST_HOLDS_ABORT") == 1;
#else
    constexpr bool abort = false;
#endif
    if (abort)
        qFatal("octomx: part file %s: %lld verified bytes are not held (after %s)", qUtf8Printable(userText(m_path)), v.total(), where);
    static std::atomic<bool> told{false};
    if (!told.exchange(true))
        qWarning("octomx: part file %s: %lld verified bytes are not held (after %s); said once", qUtf8Printable(userText(m_path)),
                 v.total(), where);
}

void PartStore::publishVerified()
{
    heldCheck("a change of what is verified");
    QMutexLocker l(&m_sh->state);   // [i77] never the file's lock: a task may hold it while the disk takes its time
    // [i77-618] a late answer of a check does not offer a file that is being moved or closed. [i77b-618] r5: nor a file
    // taken by the user before its open checked it again (setRecheckOnOpen)
    if (m_closed || m_recheckOnOpen)
        m_sh->verified.clear();
    else
        m_sh->verified = m_verified;
}

qint64 PartStore::keptBlockUnit(qint64 size)
{
    qint64 u = 256 * 1024;
    while (size / u > 4096) u *= 2;
    return u;
}

void PartStore::finalCheck(std::function<void(const FinalResult &)> done, bool blake3)
{
    auto sh = m_sh;
    const std::atomic<bool> *cancel = m_io.cancelFlag();
    m_io.run([this, sh, cancel, done, blake3] {
        testHold(QStringLiteral("final check"), cancel);
        FinalResult r;
        {   // [safe-1] the file is on the disk before it is checked and announced
            QMutexLocker l(&sh->mutex);
            if (sh->shut) {   // [i77b-618] closed meanwhile: nothing is read
                r.error = MX_TR("part file not open");
                toOwner([r, done] { done(r); });
                return;
            }
            if (sh->file && durable::syncFile(*sh->file)) durable::noteSynced(sh->path);
        }
        hash::MultiHasher h(hash::MultiHasher::Default | hash::MultiHasher::Md5 | (blake3 ? int(hash::MultiHasher::Blake) : 0));
        r.ok = hash::MultiHasher::hashFile(sh->path, h, cancel, {}, &r.error);
        if (r.ok) {
            r.hashes = h.hashes();
            r.ed2kParts = h.ed2kPartHashes();
            r.aichParts = h.aichPartHashes();
            r.tthUnit = keptBlockUnit(h.bytesHashed());   // [ver-1]
            r.tthLevel = h.tthLevel(r.tthUnit);
            if (r.tthLevel.isEmpty()) r.tthUnit = 0;
        }
        toOwner([r, done] { done(r); });
    });
}

void PartStore::moveTo(const QString &dir, const QString &name, std::function<void(bool, const QString &, const QString &)> done,
                       bool allowCopy, const QStringList &avoid)
{
    m_closed = true;
    // [i77-618] no reader opens the file from now on (before, one could while the task below synced it: on Windows a
    // read still open then makes the rename fail, a copy instead or a failed move)
    clearVerified(*m_sh);
    auto sh = m_sh;
    // [i77b-618] r5: the drive noted for that folder (setTargetFolder): an incoming drive not mounted gets nothing made
    // at its mount point (the finished file on the system's disk under it, hidden once the drive is mounted again)
    const QString noted = QDir::cleanPath(dir) == m_targetDir ? m_targetDrive : QString();
    m_io.run([this, sh, dir, name, done, allowCopy, avoid, noted] {
        testHold(QStringLiteral("move"), nullptr);
        QString err, target;
        bool ok = false;
        {
            QMutexLocker l(&sh->mutex);
            if (sh->shut) {   // [i77b-618] closed meanwhile: its file is not moved
                toOwner([done] { done(false, QString(), MX_TR("part file not open")); });
                return;
            }
            if (targetAwayNow(dir, noted)) {   // [i77b-618] r5: it waits; asked again later (or for another folder)
                const QString d = QDir::cleanPath(dir);
                toOwner([this, d] { emit targetAway(d); });
                return;
            }
            if (sh->file && durable::syncFile(*sh->file)) durable::noteSynced(sh->path);   // [safe-1]
            sh->file.reset();
            clearVerified(*sh);
            QDir().mkpath(dir);
            const QString part = sh->path;
            for (int tries = 0; tries < 50; ++tries) {   // [iss-12] a name taken meanwhile: the next free one
                target = uniqueTarget(dir, name, avoid);
                if (!writeMoveMarker(part, target)) {   // [safe-1]
                    err = MX_TR("cannot write to the incomplete folder");
                    break;
                }
                bool taken = false;
                ok = moveFile(part, target, &err, allowCopy, &taken);
                if (ok) setPath(*sh, target);
                if (ok || !taken) break;
            }
        }
        toOwner([ok, target, err, done] { done(ok, target, err); });
    });
}

void PartStore::moveExact(const QString &target, std::function<void(bool, const QString &)> done)
{
    m_closed = true;
    // [i77-618] no reader opens the file from now on (before, one could while the task below synced it: on Windows a
    // read still open then makes the rename fail, a copy instead or a failed move)
    clearVerified(*m_sh);
    auto sh = m_sh;
    m_io.run([this, sh, target, done] {
        QString err;
        bool ok = false;
        {
            QMutexLocker l(&sh->mutex);
            if (sh->shut) {   // [i77b-618] closed meanwhile: its file is not moved
                toOwner([done] { done(false, MX_TR("part file not open")); });
                return;
            }
            if (sh->file && durable::syncFile(*sh->file)) durable::noteSynced(sh->path);   // [safe-1]
            sh->file.reset();
            clearVerified(*sh);
            QDir().mkpath(QFileInfo(target).absolutePath());
            if (QFileInfo::exists(target)) {
                err = MX_TR("target exists: %1").arg(outsideText(target));
            } else {
                ok = moveFile(sh->path, target, &err);   // [iss-12] no replace, also when it appears now
                if (ok) setPath(*sh, target);
            }
        }
        toOwner([ok, err, done] { done(ok, err); });
    });
}

void PartStore::afterWrites(std::function<void()> done)
{
    m_io.run([this, done] { toOwner(done); });
}

QList<Range> PartStore::completeUnits() const
{
    QList<Range> out;
    if (m_scheme == NoUnits || m_size <= 0 || m_unit <= 0) return out;
    for (qint64 pos = 0; pos < m_size; pos += m_unit) {
        const Range u = unitAt(pos);
        if (m_verifying.contains(u.first) || !canVerifyUnit(u.first)) continue;
        if (m_have.contains(u.first, u.second)) out << u;
    }
    return out;
}

void PartStore::recheckResult(qint64 s, qint64 e, bool ok)
{
    if (ok) {
        m_have.add(s, e);
        m_verified.add(s, e);
    } else {
        m_have.remove(s, e);
        m_durable.remove(s, e);
        m_synced.remove(s, e);   // [safe-1] fetched again: claimed again only once rewritten and synced
        m_verified.remove(s, e);
    }
    publishVerified();
    emit changed();
}

void PartStore::freeze(qint64 s, qint64 e)
{
    if (e > s) m_frozen.add(s, e);
}

void PartStore::thaw(qint64 s, qint64 e)
{
    if (!m_frozen.intersects(s, e)) return;
    m_frozen.remove(s, e);
    emit changed();
}

void PartStore::reclaim(const RangeSet &proven)
{
    // only frozen bytes: nothing was written to them since they were read for the check (deliver drops their bytes, and
    // the reads were queued behind every write accepted before the freeze)
    const RangeSet r = proven.intersected(m_frozen);
    if (r.isEmpty() || m_closed) return;
    m_have.add(r);
    m_durable.add(r);
    m_unsynced.add(r);
    m_unsyncedBytes += r.total();
    if (!m_syncTimer.isActive()) m_syncTimer.start();
    emit changed();
}

void PartStore::finishInPlace(std::function<void(bool, const QString &, const QString &)> done)
{
    m_closed = true;
    // [i77-618] no reader opens the file from now on (before, one could while the task below synced it: on Windows a
    // read still open then makes the rename fail, a copy instead or a failed move)
    clearVerified(*m_sh);
    auto sh = m_sh;
    m_io.run([this, sh, done] {
        QString path;
        {
            QMutexLocker l(&sh->mutex);
            if (sh->shut) {   // [i77b-618] closed meanwhile
                toOwner([done] { done(false, QString(), MX_TR("part file not open")); });
                return;
            }
            if (sh->file && durable::syncFile(*sh->file)) durable::noteSynced(sh->path);   // synced before it is announced
            sh->file.reset();
            clearVerified(*sh);
            path = sh->path;
        }
        const bool ok = QFileInfo::exists(path);
        toOwner([ok, path, done] { done(ok, path, ok ? QString() : MX_TR("the file is gone")); });
    });
}

void PartStore::close(Pending pending, QObject *ctx, std::function<void(const Closed &)> done)
{
    shutDown(pending, false, ctx, std::move(done));
}

void PartStore::removeFile(QObject *ctx, std::function<void()> done)
{
    std::function<void(const Closed &)> d;
    if (done) d = [done](const Closed &) { done(); };
    shutDown(Pending::Drop, true, ctx, std::move(d));
}

// [i77b-618] before, close() and removeFile() took the file's lock here, on the main thread: they waited for the task that
// ran (a sync, a write, a unit's read for its hash), seconds to minutes on a busy disk. Now the store takes no new work at
// once and the closing is a task of its queue, behind that one
void PartStore::shutDown(Pending pending, bool remove, QObject *ctx, std::function<void(const Closed &)> done)
{
    const bool first = !m_shut;
    m_shut = true;
    m_closed = true;   // deliver, flushToDisk, reclaim and publishVerified take nothing in from now on
    m_syncTimer.stop();
    const bool write = first && pending == Pending::Write && !remove;
    if (first && !write) m_io.discardPending();   // writes not started: claimed by no record (only synced bytes are)
    clearVerified(*m_sh);                         // no reader opens the file from now on (the readers' lock only)
    auto sh = m_sh;
    const QPointer<QObject> guard(ctx);
    const bool guarded = ctx != nullptr;
    m_io.run([this, sh, write, remove, guard, guarded, done] {
        testHold(QStringLiteral("close"), nullptr);
        bool synced = false, failed = false;
        {
            QMutexLocker l(&sh->mutex);
            if (write && sh->file) {   // every write queued before it ran before it
                synced = syncPart(*sh->file, true);
                failed = !synced;
                if (synced) durable::noteSynced(sh->path);
            }
            sh->file.reset();
            sh->shut = true;
            clearVerified(*sh);
            if (remove && !QFile::remove(sh->path) && QFileInfo::exists(sh->path))
                qWarning("octomx: part file %s could not be removed at its closing", qUtf8Printable(userText(sh->path)));
        }
        // [i77b-618] review: in the log also when nobody waits for the result
        if (failed)
            qWarning("octomx: part file %s: its closing sync failed: what was written after its last sync is not claimed",
                     qUtf8Printable(userText(sh->path)));
        // (the store lives until its last task has ended, and this comes after the results of the writes before it: what
        // they wrote is durable there. A write dropped before, by discardPending, never is: it is not claimed)
        IoQueue::post(this, [this, synced, failed, guard, guarded, done] {
            if (synced) {
                RangeSet w = written();
                w.remove(m_syncFailed);   // (a periodic sync that failed after the close began: not claimed)
                m_synced.add(w);
            }
            if (!done || (guarded && !guard)) return;
            Closed r;
            r.held = persistable();
            r.verified = persistableVerified();
            r.failed = failed;
            done(r);
        });
    });
}

void PartStore::sha1Range(qint64 s, qint64 e, std::function<void(const QByteArray &)> done)
{
    auto sh = m_sh;
    m_io.run([this, sh, s, e, done] {
        QByteArray out;
        {
            QMutexLocker l(&sh->mutex);
            if (sh->file && sh->file->seek(s)) {
                QCryptographicHash h(QCryptographicHash::Sha1);
                qint64 left = e - s;
                bool ok = true;
                while (left > 0) {
                    const QByteArray b = sh->file->read(qMin<qint64>(left, 1 << 20));
                    if (b.isEmpty()) { ok = false; break; }
                    h.addData(b);
                    left -= b.size();
                }
                if (ok) out = h.result();
            }
        }
        toOwner([out, done] { done(out); });
    });
}

void PartStore::sha1Ranges(const QList<Range> &ranges, std::function<void(const QList<QByteArray> &)> done)
{
    auto sh = m_sh;
    m_io.run([this, sh, ranges, done] {
        QList<QByteArray> out;
        {
            QMutexLocker l(&sh->mutex);
            for (const Range &r : ranges) {
                QByteArray res;
                if (sh->file && sh->file->seek(r.first)) {
                    QCryptographicHash h(QCryptographicHash::Sha1);
                    qint64 left = r.second - r.first;
                    while (left > 0) {
                        const QByteArray b = sh->file->read(qMin<qint64>(left, 1 << 20));
                        if (b.isEmpty()) break;
                        h.addData(b);
                        left -= b.size();
                    }
                    if (left == 0) res = h.result();
                }
                out << res;
            }
        }
        toOwner([out, done] { done(out); });
    });
}

QByteArray PartStore::readVerified(qint64 off, qint64 len) const
{
    return verifiedReader()(off, len);
}

std::function<QByteArray(qint64, qint64)> PartStore::verifiedReader() const
{
    std::shared_ptr<Shared> sh = m_sh;
    return [sh](qint64 off, qint64 len) -> QByteArray {
        QString path;
        {
            QMutexLocker l(&sh->state);   // [i77] not behind a write or a sync of the file
            if (len <= 0 || off < 0 || !sh->verified.contains(off, off + len)) return {};
            path = sh->path;
        }
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly) || !f.seek(off)) return {};
        return f.read(qMin<qint64>(len, 16 << 20));
    };
}

void PartStore::pieceMap(int cells, const RangeSet &inFlight, QByteArray *state, QByteArray *fill) const
{
    if (m_size <= 0) {
        state->clear();
        fill->clear();
        return;
    }
    // without fine units nothing can be verified before the whole-file check: the held bytes are
    // what TransferInfo::done counts, so they are the "complete" part of the map
    const RangeSet complete = m_scheme == NoUnits ? m_have : m_verified;
    // in progress: the requested ranges, plus (fine units) the bytes already received for a unit
    // that is still arriving or is being checked now; held bytes of a unit nobody sends any more
    // are neither (not verified, not arriving)
    RangeSet progress = inFlight;
    if (m_scheme != NoUnits) {
        RangeSet pending = m_have;
        pending.remove(m_verified);
        if (!pending.isEmpty()) {
            for (const Range &r : inFlight.ranges()) {
                for (qint64 u = unitAt(r.first).first; u < r.second;) {
                    const Range ur = unitAt(u);
                    if (ur.second <= ur.first) break;
                    progress.add(pending.intersected(ur.first, ur.second));
                    u = ur.second;
                }
            }
            for (qint64 u : m_verifying) {
                const Range ur = unitAt(u);
                progress.add(pending.intersected(ur.first, ur.second));
            }
        }
    }
    condensePieceMap(cells, {Range(0, m_size)}, complete, progress, state, fill);
}

void PartStore::mapOf(int cells, qint64 size, const RangeSet &complete, QByteArray *state, QByteArray *fill)
{
    state->clear();
    fill->clear();
    if (size > 0) condensePieceMap(cells, {Range(0, size)}, complete, RangeSet(), state, fill);
}

void condensePieceMap(int cells, const QList<Range> &spans, const RangeSet &complete, const RangeSet &progress,
                      QByteArray *state, QByteArray *fill)
{
    state->clear();
    fill->clear();
    qint64 total = 0;
    for (const Range &r : spans) total += qMax<qint64>(0, r.second - r.first);
    if (total <= 0 || cells <= 0) return;
    const int n = int(qMin<qint64>(cells, total));
    state->fill(char(0), n);
    fill->fill(char(0), n);
    int si = 0;              // span holding the current axis position
    qint64 spanAxis = 0;     // axis position where span si starts
    for (int i = 0; i < n; ++i) {
        const qint64 s = total * i / n, e = total * (i + 1) / n;   // e > s since n <= total
        qint64 done = 0;
        bool moving = false;
        // walk the spans covering axis [s, e)
        while (si < spans.size() && spanAxis + (spans[si].second - spans[si].first) <= s) {
            spanAxis += qMax<qint64>(0, spans[si].second - spans[si].first);
            ++si;
        }
        qint64 a = spanAxis;
        for (int k = si; k < spans.size() && a < e; ++k) {
            const qint64 len = qMax<qint64>(0, spans[k].second - spans[k].first);
            const qint64 from = qMax(s, a), to = qMin(e, a + len);
            if (to > from) {
                const qint64 bs = spans[k].first + (from - a), be = spans[k].first + (to - a);
                done += complete.coveredIn(bs, be);
                if (!moving && progress.intersects(bs, be)) {
                    RangeSet p = progress.intersected(bs, be);
                    p.remove(complete);
                    moving = !p.isEmpty();
                }
            }
            a += len;
        }
        const qint64 len = e - s;
        int f = int((done * 255 + len / 2) / len);
        if (done > 0 && f < 1) f = 1;
        if (done < len && f > 254) f = 254;
        (*fill)[i] = char(f);
        (*state)[i] = char(done >= len ? 2 : moving ? 1 : 0);
    }
}

} // namespace mx::engine
