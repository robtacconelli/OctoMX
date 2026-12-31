// SPDX-License-Identifier: GPL-3.0-or-later
// [i77] see mx/stall_watch.h
#include "mx/stall_watch.h"
#include "mx/crash_handler.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTimer>

#include <atomic>
#include <functional>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <cstring>
#include <mutex>
#include <thread>

#if defined(Q_OS_WIN)
#include <windows.h>
#include <psapi.h>
#else
#include <cerrno>
#include <csignal>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#if __has_include(<execinfo.h>)   // [i77-618] not with musl: the window's thread is then told without frames
#include <execinfo.h>
#define MX_STALL_FRAMES 1
#endif
#if defined(Q_OS_LINUX)
#include <QtCore/QDir>
#include <sys/syscall.h>
#endif
#endif

namespace mx::stallwatch {
namespace {


qint64 nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct State {
    std::atomic<qint64> lastTurn{0};
    std::atomic<int> reports{0};
    std::mutex mutex;
    std::condition_variable wake;
    bool stop = false;
    std::thread thread;
    QTimer *timer = nullptr;
    int stallMs = 20000;
};
State *g_state = nullptr;
std::atomic<bool> g_stopping{false};   // [i77-618] stop() or the program closes: no look goes on, no signal is sent
std::atomic<bool> g_closing{false};

// "module+0xoffset", the module without its folder
QString frameText(quintptr a, const char *module, quintptr base)
{
    QString name = module ? QString::fromLocal8Bit(module) : QStringLiteral("?");
    name = name.section(QLatin1Char('/'), -1).section(QLatin1Char('\\'), -1);
    return name + QStringLiteral("+0x") + QString::number(qulonglong(a - base), 16);
}

#if !defined(Q_OS_WIN)
// ---------------------------------------------------------------------------------------------- Linux, macOS
constexpr int kMaxFrames = 48;
// [i77-618] only the window's thread is asked for its frames (the other threads: their state, kernel wait and system
// call, read from /proc; a signal to them would end a select() of a library with EINTR, and a thread in a disk wait
// answers only when the wait ends). g_target says which thread may answer: the handler of any other (or of a late
// answer after the watch gave up) writes nothing
void *g_frames[kMaxFrames];
std::atomic<int> g_count{-1};
std::atomic<long> g_target{0};   // 0: nobody; -1: the asked thread writes its frames now
std::atomic<int> g_late{0};      // [i77-618] answers that wrote nothing (lateAnswers)
int g_signal = 0;
pthread_t g_mainThread;

long selfKey()
{
#if defined(Q_OS_LINUX)
    return long(syscall(SYS_gettid));
#else
    return pthread_equal(pthread_self(), g_mainThread) ? 1 : 0;
#endif
}

void onLook(int)
{
    const int saved = errno;
    long me = selfKey();
    if (me > 0 && g_target.compare_exchange_strong(me, -1)) {
#ifdef MX_STALL_FRAMES
        g_count.store(backtrace(g_frames, kMaxFrames));
#else
        g_count.store(0);
#endif
        g_target.store(0);
    } else {
        g_late.fetch_add(1);   // asked of another thread, or given up already: nothing written
    }
    errno = saved;
}

QString framesText(int n)
{
    QStringList out;
    for (int i = 0; i < n; ++i) {
        Dl_info info = {};
        const quintptr a = quintptr(g_frames[i]);
        if (dladdr(g_frames[i], &info) && info.dli_fname)
            out << frameText(a, info.dli_fname, quintptr(info.dli_fbase));
        else
            out << QStringLiteral("0x") + QString::number(qulonglong(a), 16);
    }
#ifndef MX_STALL_FRAMES
    out << QStringLiteral("(no frames in this build)");
#endif
    return out.join(QStringLiteral(" "));
}

// asks the thread `key` for its frames: up to 1.5 s for its handler (a thread waiting in the kernel runs it when the
// wait ends); given up, a late handler finds g_target changed and writes nothing
QString ask(long key, const std::function<bool()> &send)
{
    g_count.store(-1);
    g_target.store(key);
    if (!send()) {
        g_target.store(0);
        return QString();
    }
    for (int i = 0; i < 150 && !g_stopping.load(); ++i) {
        const int n = g_count.load();
        if (n >= 0)
            return framesText(n);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    long expected = key;
    if (g_target.compare_exchange_strong(expected, 0))
        return QStringLiteral("(no answer: it waits in the system)");
    for (int i = 0; i < 100 && g_target.load() != 0; ++i)   // it writes now: a moment
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const int n = g_count.load();
    return n >= 0 ? framesText(n) : QStringLiteral("(no answer: it waits in the system)");
}

#if defined(Q_OS_LINUX)
constexpr qint64 kLookMaxMs = 5000;   // [i77-618] a whole look; the threads after it are listed without a look

QByteArray small(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.read(512).trimmed() : QByteArray();
}

QStringList look()
{
    QStringList lines;
    const qint64 began = nowMs();
    const QString tasks = QStringLiteral("/proc/self/task");
    const QStringList tids = QDir(tasks).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    const pid_t pid = getpid();
    for (const QString &tid : tids) {
        if (g_stopping.load() || nowMs() - began > kLookMaxMs) {   // [i77-618]
            lines << QStringLiteral("thread %1: not looked at (the look ended)").arg(tid);
            continue;
        }
        const QString dir = tasks + QLatin1Char('/') + tid;
        const QByteArray stat = small(dir + QStringLiteral("/stat"));
        const qsizetype close = stat.lastIndexOf(')');
        const QByteArray state = close > 0 ? stat.mid(close + 2, 1) : QByteArray("?");
        const QByteArray sys = small(dir + QStringLiteral("/syscall")).split(' ').value(0);
        const bool main = tid.toInt() == pid;
        QString stack;
        if (main)
            stack = QStringLiteral(": ") + ask(pid, [pid] { return syscall(SYS_tgkill, pid, pid, g_signal) == 0; });
        lines << QStringLiteral("thread \"%1\" %2%3: state %4, wait %5, system call %6%7")
                     .arg(QString::fromLatin1(small(dir + QStringLiteral("/comm"))), tid,
                          main ? QStringLiteral(" (the window's thread)") : QString(), QString::fromLatin1(state),
                          QString::fromLatin1(small(dir + QStringLiteral("/wchan"))), QString::fromLatin1(sys), stack);
    }
    return lines;
}
#else
QStringList look()
{
    const QString frames = ask(1, [] { return pthread_kill(g_mainThread, g_signal) == 0; });
    if (frames.isEmpty())
        return {};
    return {QStringLiteral("the window's thread: ") + frames};
}
#endif

void prepare()
{
    g_mainThread = pthread_self();
#if defined(Q_OS_LINUX)
    g_signal = SIGRTMIN + 7;
#else
    g_signal = SIGUSR2;
#endif
#ifdef MX_STALL_FRAMES
    void *warm[2];
    backtrace(warm, 2);   // loads the unwinder now, not in the handler
#endif
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = onLook;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(g_signal, &sa, nullptr);
}
#else
// ---------------------------------------------------------------------------------------------- Windows
// [i77-618] only the instruction the window's thread stands at: while it is suspended nothing but GetThreadContext runs
// (an unwind can take a lock the suspended thread holds: the freeze would become for good), and its module is found in
// a list made at the start (GetModuleFileName takes the loader's lock). A module loaded later: its address alone
HANDLE g_main = nullptr;
struct Module {
    quintptr base = 0, end = 0;
    QByteArray name;
};
QList<Module> g_modules;

void prepare()
{
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    HMODULE mods[512];
    DWORD needed = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &needed)) {
        for (DWORD i = 0; i < qMin<DWORD>(needed / sizeof(HMODULE), 512); ++i) {
            MODULEINFO mi = {};
            char name[MAX_PATH] = {};
            if (!GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi) || !GetModuleFileNameA(mods[i], name, MAX_PATH))
                continue;
            Module m;
            m.base = quintptr(mi.lpBaseOfDll);
            m.end = m.base + mi.SizeOfImage;
            m.name = QByteArray(name);
            g_modules << m;
        }
    }
}

QStringList look()
{
#if defined(_M_X64) || defined(__x86_64__)
    if (!g_main)
        return {};
    if (SuspendThread(g_main) == DWORD(-1))
        return {};
    CONTEXT c;
    std::memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_CONTROL;
    const bool got = GetThreadContext(g_main, &c);
    ResumeThread(g_main);
    if (!got)
        return {};
    const quintptr rip = quintptr(c.Rip);
    for (const Module &m : std::as_const(g_modules))
        if (rip >= m.base && rip < m.end)
            return {QStringLiteral("the window's thread: ") + frameText(rip, m.name.constData(), m.base)};
    return {QStringLiteral("the window's thread: 0x") + QString::number(qulonglong(rip), 16)};
#else
    return {};
#endif
}
#endif

void report(qint64 stoodMs)
{
    if (g_closing.load() || g_stopping.load())   // [i77-618] a slow close is no stall: no signal during a save
        return;
    const QStringList lines = look();
    qWarning("octomx: the window's thread has not turned for %lld s; what the threads of OctoMX do now (%lld lines):",
             stoodMs / 1000, qint64(lines.size()));
    // [i77-618] which build: tools/crash-names.py finds the symbol file by it and names the frames
    qWarning("octomx: stall: build: %s", mx::crash::programBuild().constData());
    for (const QString &l : lines)
        qWarning("octomx: stall: %s", qUtf8Printable(l));
    ++g_state->reports;
}

void run(State *s)
{
    std::unique_lock<std::mutex> l(s->mutex);
    qint64 stuckSince = -1, nextReport = 0, lastLook = nowMs();
    while (!s->stop) {
        s->wake.wait_for(l, std::chrono::milliseconds(qBound(50, s->stallMs / 20, 1000)));
        if (s->stop)
            break;
        const qint64 now = nowMs();
        // the computer slept (this thread woke much later than asked): what stood meanwhile is no stall
        if (now - lastLook > qMax(5000, s->stallMs / 2))
            s->lastTurn.store(now);
        lastLook = now;
        const qint64 stood = now - s->lastTurn.load();
        if (stood < s->stallMs) {
            if (stuckSince >= 0 && !g_closing.load())   // [i77-618] nothing from the close
                qWarning("octomx: the window's thread turns again: it stood %lld s", (now - stuckSince) / 1000);
            stuckSince = -1;
            continue;
        }
        if (stuckSince < 0) {
            stuckSince = s->lastTurn.load();
            nextReport = 0;
        }
        if (stood >= nextReport) {
            l.unlock();
            report(stood);
            l.lock();
            nextReport = nextReport == 0 ? qint64(s->stallMs) * 5 : std::numeric_limits<qint64>::max();
        }
    }
}

} // namespace

void start(int stallMs)
{
    if (g_state)
        return;
    g_state = new State;
    g_state->stallMs = qMax(100, stallMs);
    g_state->lastTurn.store(nowMs());
    prepare();
    State *s = g_state;
    s->timer = new QTimer;
    s->timer->setInterval(qBound(20, s->stallMs / 40, 500));
    QObject::connect(s->timer, &QTimer::timeout, s->timer, [s] { s->lastTurn.store(nowMs()); });
    s->timer->start();
    g_stopping.store(false);
    g_closing.store(false);
    if (QCoreApplication *app = QCoreApplication::instance())   // [i77-618] the close is no stall
        QObject::connect(app, &QCoreApplication::aboutToQuit, s->timer, [] { closing(); });
    s->thread = std::thread(run, s);
}

void stop()
{
    State *s = g_state;
    if (!s)
        return;
    g_stopping.store(true);   // [i77-618] a look under way ends at once
    {
        std::lock_guard<std::mutex> l(s->mutex);
        s->stop = true;
    }
    s->wake.notify_all();
    if (s->thread.joinable())
        s->thread.join();
    delete s->timer;
    g_state = nullptr;
    delete s;
}

int reports() { return g_state ? g_state->reports.load() : 0; }

void closing() { g_closing.store(true); }

int lateAnswers()
{
#if defined(Q_OS_WIN)
    return 0;
#else
    return g_late.load();
#endif
}

} // namespace mx::stallwatch
