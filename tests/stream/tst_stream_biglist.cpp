// SPDX-License-Identifier: GPL-3.0-or-later
// [i77-618] Issue 77: a big shared library on a slow external disk. The real core (library, engine, the network manager)
// with the real BitTorrent plugin, offline on 127.0.0.1, sharing some thousands of files in some hundreds of folders;
// every look of the disk for a path made slow on every thread (stat, statx, lstat, realpath, access, opendir: the C
// library's calls in this program are taken here, Qt and OctoMX make them through it), as on a cold or busy external
// hard disk. The event loop of the window's thread is watched through the first scan and the list it gives the
// networks, a list that changes by one file (a rescan), and a rescan that changes nothing: no stretch without a turn may
// reach the bound, and the looks made on the window's thread are counted per phase (a loop over the files or folders
// there is thousands of them).
//
// Environment: MX_BIGLIST_FILES (default 3000) files in MX_BIGLIST_FOLDERS (default 300) folders; MX_BIGLIST_LOOK_US
// (default 2000): each look of the disk.
#include <QtTest/QTest>

#include "bt_plugin.h"
#include "bt_plugin_impl.h"
#include "core/library.h"
#include "stream_support.h"

#if defined(Q_OS_LINUX)
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <atomic>

namespace {
std::atomic<int> g_lookUs{0};
std::atomic<int> g_onMain{0}, g_elsewhere{0};

void look()
{
    const int us = g_lookUs.load(std::memory_order_relaxed);
    if (us <= 0) return;
    const QCoreApplication *app = QCoreApplication::instance();
    if (app && QThread::currentThread() == app->thread()) ++g_onMain;
    else ++g_elsewhere;
    usleep(useconds_t(us));
}

template <typename Fn> Fn real(const char *name)
{
    return reinterpret_cast<Fn>(dlsym(RTLD_NEXT, name));
}
} // namespace

extern "C" {
int stat(const char *p, struct stat *b)
{
    static const auto fn = real<int (*)(const char *, struct stat *)>("stat");
    look();
    return fn(p, b);
}
int lstat(const char *p, struct stat *b)
{
    static const auto fn = real<int (*)(const char *, struct stat *)>("lstat");
    look();
    return fn(p, b);
}
int stat64(const char *p, struct stat64 *b)
{
    static const auto fn = real<int (*)(const char *, struct stat64 *)>("stat64");
    look();
    return fn(p, b);
}
int lstat64(const char *p, struct stat64 *b)
{
    static const auto fn = real<int (*)(const char *, struct stat64 *)>("lstat64");
    look();
    return fn(p, b);
}
int fstatat(int d, const char *p, struct stat *b, int f)
{
    static const auto fn = real<int (*)(int, const char *, struct stat *, int)>("fstatat");
    if (p && *p) look();
    return fn(d, p, b, f);
}
int fstatat64(int d, const char *p, struct stat64 *b, int f)
{
    static const auto fn = real<int (*)(int, const char *, struct stat64 *, int)>("fstatat64");
    if (p && *p) look();
    return fn(d, p, b, f);
}
int statx(int d, const char *p, int f, unsigned int m, struct statx *b)
{
    static const auto fn = real<int (*)(int, const char *, int, unsigned int, struct statx *)>("statx");
    if (p && *p) look();   // (an empty path with AT_EMPTY_PATH is the open file's: no look of a path)
    return fn(d, p, f, m, b);
}
char *realpath(const char *p, char *r)
{
    static const auto fn = real<char *(*)(const char *, char *)>("realpath");
    look();
    return fn(p, r);
}
char *__realpath_chk(const char *p, char *r, size_t n)   // (realpath of a build with _FORTIFY_SOURCE)
{
    static const auto fn = real<char *(*)(const char *, char *, size_t)>("__realpath_chk");
    look();
    return fn(p, r, n);
}
char *canonicalize_file_name(const char *p)
{
    static const auto fn = real<char *(*)(const char *)>("canonicalize_file_name");
    look();
    return fn(p);
}
int access(const char *p, int m)
{
    static const auto fn = real<int (*)(const char *, int)>("access");
    look();
    return fn(p, m);
}
DIR *opendir(const char *p)
{
    static const auto fn = real<DIR *(*)(const char *)>("opendir");
    look();
    return fn(p);
}
}
#endif

using namespace mx;
using namespace mx::stest;

#if defined(Q_OS_LINUX) && defined(MX_TEST_HOOKS)
namespace {

constexpr int kBoundMs = 1500;

class Gaps {
public:
    Gaps()
    {
        m_clock.start();
        m_last = 0;
        m_timer.setInterval(10);
        QObject::connect(&m_timer, &QTimer::timeout, [this] {
            const qint64 now = m_clock.elapsed();
            if (now - m_last >= 300) gaps << qMakePair(m_last, now - m_last);
            longest = qMax(longest, now - m_last);
            m_last = now;
        });
        m_timer.start();
    }
    void reset() { longest = 0; gaps.clear(); }
    qint64 now() const { return m_clock.elapsed(); }
    qint64 longest = 0;
    QList<QPair<qint64, qint64>> gaps;

private:
    QElapsedTimer m_clock;
    QTimer m_timer;
    qint64 m_last = 0;
};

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
}

} // namespace
#endif

class TstStreamBigList : public QObject {
    Q_OBJECT
private slots:
    void bigLibraryOnASlowDiskTurns();
};

void TstStreamBigList::bigLibraryOnASlowDiskTurns()
{
#if !defined(Q_OS_LINUX) || !defined(MX_TEST_HOOKS)
    QSKIP("the C library's calls are taken on Linux, in builds with the test seams (MX_TEST_HOOKS)");
#else
    const int files = qEnvironmentVariableIsSet("MX_BIGLIST_FILES") ? qEnvironmentVariableIntValue("MX_BIGLIST_FILES") : 3000;
    const int folders = qMax(1, qEnvironmentVariableIsSet("MX_BIGLIST_FOLDERS") ? qEnvironmentVariableIntValue("MX_BIGLIST_FOLDERS") : 300);
    const int lookUs = qEnvironmentVariableIsSet("MX_BIGLIST_LOOK_US") ? qEnvironmentVariableIntValue("MX_BIGLIST_LOOK_US") : 2000;
    StreamEnv env(QStringLiteral("biglist"));
    env.configure = [](Settings *s) { localBt(s); };
    const QString lib = env.root + QStringLiteral("/lib");
    for (int i = 0; i < files; ++i) {
        const QString dir = lib + QStringLiteral("/Sample Season %1").arg(i % folders, 3, 10, QLatin1Char('0'));
        QDir().mkpath(dir);
        QFile f(dir + QStringLiteral("/Sample Show %1.avi").arg(i, 5, 10, QLatin1Char('0')));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray("Sample ") + QByteArray::number(i));
    }
    env.addPlugin(Net::ED2K, NetworkPlugin::CanServe);
    NetworkPlugin *bt = createBitTorrentPlugin();
    env.up({bt});
    auto *btImpl = static_cast<bt::BtPlugin *>(bt);
    Library *library = qobject_cast<Library *>(env.core->library());
    QVERIFY(library);
    int scans = 0, lists = 0;
    QObject::connect(library, &Library::scanFinished, [&] { ++scans; });
    QObject::connect(library, &Library::sharedFilesUpdated, [&](const QList<SharedFile> &) { ++lists; });
    QTest::qWait(500);
    struct Phase { const char *name; qint64 longest; int onMain; int elsewhere; qint64 ms; };
    QList<Phase> phases;
    Gaps gaps;
    g_lookUs.store(lookUs);
    const auto phase = [&](const char *name, const std::function<void()> &act, const std::function<bool()> &done, int ms) {
        gaps.reset();
        const int main0 = g_onMain.load(), else0 = g_elsewhere.load();
        const qint64 t0 = gaps.now();
        act();
        const bool ok = QTest::qWaitFor([&] { return done() && btListsWaitingForTests() == 0; }, ms);
        QTest::qWait(1000);   // what follows the list
        phases << Phase{name, gaps.longest, g_onMain.load() - main0, g_elsewhere.load() - else0, gaps.now() - t0};
        qInfo("%s: the library lists %lld files; BitTorrent took %d lists, asked the disk for %d real paths on the window's "
              "thread so far", name, static_cast<long long>(library->sharedFiles().size()), btImpl->counts().listsApplied,
              bt::BtPlugin::pathAsksOnMainForTests());
        for (const auto &g : std::as_const(gaps.gaps))
            qInfo("%s: the event loop stood still from %lld ms for %lld ms", name, static_cast<long long>(g.first - t0),
                  static_cast<long long>(g.second));
        return ok;
    };
    const int timeout = 120000 + files * lookUs / 50;
    const int scans0 = scans, lists0 = lists;   // (the scan of the start, with no shared folder)
    const bool first = phase("the first scan", [&] { library->addFolder(lib, true); }, [&] {
        return scans > scans0 && lists > lists0 && library->sharedFiles().size() >= files;
    }, timeout);
    const int listsBefore = lists, scansBefore = scans;
    const bool one = phase("one file more", [&] {
        QFile f(lib + QStringLiteral("/Sample Season 000/Sample Show extra.avi"));
        if (f.open(QIODevice::WriteOnly)) f.write("Sample extra");
        f.close();
        library->rescan();
    }, [&] { return scans > scansBefore && lists > listsBefore; }, timeout);
    const int scans2 = scans;
    const bool again = phase("a rescan", [&] { library->rescan(); }, [&] { return scans > scans2; }, timeout);
    // the next start: the library knows every file from its database, the whole list comes at once (as in the issue)
    g_lookUs.store(0);
    env.down();
    bt = createBitTorrentPlugin();
    btImpl = static_cast<bt::BtPlugin *>(bt);
    g_lookUs.store(lookUs);
    gaps.reset();
    const int startMain0 = g_onMain.load(), startElse0 = g_elsewhere.load(), applied0 = 0;
    const qint64 st0 = gaps.now();
    env.addPlugin(Net::ED2K, NetworkPlugin::CanServe);
    env.up({bt});
    const qint64 upMs = gaps.now() - st0;
    library = qobject_cast<Library *>(env.core->library());
    QVERIFY(library);
    const bool restart = QTest::qWaitFor([&] {
        return library->sharedFiles().size() > files && btImpl->counts().listsApplied > applied0 && btListsWaitingForTests() == 0;
    }, timeout);
    QTest::qWait(3000);
    phases << Phase{"the next start", qMax(gaps.longest, upMs), g_onMain.load() - startMain0, g_elsewhere.load() - startElse0, gaps.now() - st0};
    qInfo("the next start: the core's start took %lld ms; the library lists %lld files; BitTorrent took %d lists, asked the disk "
          "for %d real paths on the window's thread so far", static_cast<long long>(upMs),
          static_cast<long long>(library->sharedFiles().size()), btImpl->counts().listsApplied, bt::BtPlugin::pathAsksOnMainForTests());
    for (const auto &g : std::as_const(gaps.gaps))
        qInfo("the next start: the event loop stood still from %lld ms for %lld ms", static_cast<long long>(g.first - st0),
              static_cast<long long>(g.second));
    g_lookUs.store(0);
    qint64 longest = 0;
    for (const Phase &p : std::as_const(phases)) {
        qInfo("%d files in %d folders, each look %d us; %s: %lld ms, the longest stretch without a turn %lld ms, looks on the "
              "window's thread %d, on other threads %d", files, folders, lookUs, p.name, static_cast<long long>(p.ms),
              static_cast<long long>(p.longest), p.onMain, p.elsewhere);
        longest = qMax(longest, p.longest);
    }
    QVERIFY2(first && one && again && restart, "a scan or its list did not come");
    QVERIFY2(longest < kBoundMs, qPrintable(QStringLiteral("the window's thread stood still %1 ms").arg(longest)));
    env.down();
#endif
}

QTEST_MAIN(TstStreamBigList)
#include "tst_stream_biglist.moc"
