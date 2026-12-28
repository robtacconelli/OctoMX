// SPDX-License-Identifier: GPL-3.0-or-later
#include "mx/upload_stall.h"

#include <QtNetwork/QAbstractSocket>

#include <atomic>
#include <utility>

#if defined(Q_OS_WIN)
#include <winsock2.h>
#include <cstddef>
#elif defined(Q_OS_LINUX)
#include <linux/sockios.h>
#include <sys/ioctl.h>
#elif defined(Q_OS_MACOS)
#include <sys/socket.h>
#endif

namespace mx {

// ---------------------------------------------------------------- [ed2kslots-617] r2 the slow rule
namespace {
SlowTimes s_slowTimes;   // the networks' threads: the main one (all four plugins run there)
}

SlowTimes slowTimes() { return s_slowTimes; }

void setSlowTimesForTests(const SlowTimes &t) { s_slowTimes = t; }

void SlowWatch::start(qint64 nowMs, qint64 taken, qint64 partBps, qint64 linkMs)
{
    m_points.clear();
    m_partSum = 0;
    m_ref = partBps;
    m_points.append({nowMs, taken, linkMs, 0});
}

bool SlowWatch::sampleTotal(qint64 nowMs, qint64 taken, qint64 partBps, qint64 linkMs, qint64 windowMs)
{
    const qint64 lastMs = std::exchange(m_lastMs, nowMs);
    if (partBps <= 0) {   // no limit: no part to judge by (and a window from the moment there is one again)
        m_points.clear();
        m_base = taken;
        return false;
    }
    // what was taken before the slot, not known before this call; [ed2kslots-617] r3 a gap of the clock: nothing known of
    // it, a window from here
    if (m_base < 0 || sampleGap(lastMs, nowMs)) {
        m_points.clear();
        m_base = taken;
        return false;
    }
    if (m_points.isEmpty()) {   // a fresh upload: its window opens with its first byte taken
        if (taken > m_base) start(nowMs, taken, partBps, linkMs);
        else m_base = taken;   // the measure went back (StallWatch::sample)
        return false;
    }
    // its part changed: judged from now; the measure went back: from now too
    if (partBps > m_ref * kSlowPartChange || partBps * kSlowPartChange < m_ref || taken < m_points.constLast().taken) {
        start(nowMs, taken, partBps, linkMs);
        return false;
    }
    m_partSum += partBps * (nowMs - lastMs);
    m_points.append({nowMs, taken, linkMs, m_partSum});
    while (m_points.size() > 1 && nowMs - m_points.at(1).ms >= windowMs) m_points.removeFirst();
    const Point &f = m_points.constFirst();
    const qint64 span = nowMs - f.ms;
    if (span <= 0 || span < windowMs) return false;
    m_spanMs = span;
    m_takenBps = (taken - f.taken) * 1000 / span;
    // [ed2kslots-617] r3 the smaller of the window's mean part and the part now: a limit cut by less than kSlowPartChange
    // times (300 to 160 KiB/s) judged a client at 20 KiB/s by the mean (230) and gave its slot back at 12.5 % of its part
    m_partBps = qMin((m_partSum - f.partSum) / span, partBps);
    return stallMostlyLink(linkMs - f.linkMs, span) && m_takenBps * kSlowPartDivisor < m_partBps;
}

#if defined(Q_OS_WIN)
namespace {
// [ed2kslots-617] r2 SIO_TCP_INFO and TCP_INFO_v0 (Windows 10 1703 and later), as Microsoft documents them:
// learn.microsoft.com/en-us/windows/win32/winsock/sio-tcp-info and
// learn.microsoft.com/en-us/windows/win32/api/mstcpip/ns-mstcpip-tcp_info_v0. The toolchain's mstcpip.h declares
// them only from NTDDI_WIN10_RS2 on and the program is built for _WIN32_WINNT 0x0A00 (NTDDI 0x0A000000): a copy of
// the documented layout here, the code from the documented definition _WSAIORW(IOC_VENDOR, 39)
#ifndef SIO_TCP_INFO
#define SIO_TCP_INFO _WSAIORW(IOC_VENDOR, 39)
#endif
struct TcpInfoV0 {
    int State;                // TCPSTATE
    ULONG Mss;
    ULONG64 ConnectionTimeMs;
    BOOLEAN TimestampsEnabled;
    ULONG RttUs;
    ULONG MinRttUs;
    ULONG BytesInFlight;      // "The current number of sent bytes that are unacknowledged."
    ULONG Cwnd;
    ULONG SndWnd;
    ULONG RcvWnd;
    ULONG RcvBuf;
    ULONG64 BytesOut;
    ULONG64 BytesIn;
    ULONG BytesReordered;
    ULONG BytesRetrans;
    ULONG FastRetrans;
    ULONG DupAcksIn;
    ULONG TimeoutEpisodes;
    UCHAR SynRetrans;
};
static_assert(offsetof(TcpInfoV0, BytesInFlight) == 28 && sizeof(TcpInfoV0) == 88, "TCP_INFO_v0 as documented");
std::atomic<bool> s_noTcpInfo{false};
} // namespace
#endif

namespace {
std::atomic<bool> s_unsentHiddenForTests{false};   // [upwin-617]
}

void setSystemUnsentHiddenForTests(bool hidden) { s_unsentHiddenForTests.store(hidden, std::memory_order_relaxed); }

bool systemTellsNothing()
{
    if (s_unsentHiddenForTests.load(std::memory_order_relaxed)) return true;
#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
    return false;
#elif defined(Q_OS_WIN)
    return s_noTcpInfo.load(std::memory_order_relaxed);
#else
    return true;
#endif
}

qint64 systemUnsent(const QAbstractSocket *s)
{
    if (!s || s->state() != QAbstractSocket::ConnectedState) return 0;
    if (s_unsentHiddenForTests.load(std::memory_order_relaxed)) return 0;   // [upwin-617] as a system that tells nothing
    const qintptr fd = s->socketDescriptor();
    if (fd < 0) return 0;
#if defined(Q_OS_LINUX)
    int n = 0;
    return ::ioctl(int(fd), SIOCOUTQ, &n) == 0 ? qMax(0, n) : 0;
#elif defined(Q_OS_MACOS)
    int n = 0;
    socklen_t len = sizeof(n);
    return ::getsockopt(int(fd), SOL_SOCKET, SO_NWRITE, &n, &len) == 0 ? qMax(0, n) : 0;
#elif defined(Q_OS_WIN)
    if (s_noTcpInfo.load(std::memory_order_relaxed)) return 0;
    DWORD version = 0, got = 0;
    TcpInfoV0 info = {};
    if (::WSAIoctl(SOCKET(fd), SIO_TCP_INFO, &version, sizeof(version), &info, sizeof(info), &got, nullptr, nullptr) != 0) {
        // refused (an older Windows: WSAEINVAL; a layer that does not know it): not asked again. Not for a connection
        // that ended meanwhile
        const int e = ::WSAGetLastError();
        if (e != WSAENOTCONN && e != WSAENOTSOCK && e != WSAECONNRESET && e != WSAECONNABORTED) s_noTcpInfo.store(true, std::memory_order_relaxed);
        return 0;
    }
    return got >= sizeof(info) ? qint64(info.BytesInFlight) : 0;
#else
    return 0;
#endif
}

} // namespace mx
