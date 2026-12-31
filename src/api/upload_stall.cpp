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
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <cstddef>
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

// SIO_TCP_INFO of a connected socket into *info; false where it is not told (refused: not asked again, unless the
// connection ended meanwhile)
bool tcpInfo(qintptr fd, TcpInfoV0 *info)
{
    if (s_noTcpInfo.load(std::memory_order_relaxed)) return false;
    DWORD version = 0, got = 0;
    *info = {};
    if (::WSAIoctl(SOCKET(fd), SIO_TCP_INFO, &version, sizeof(version), info, sizeof(*info), &got, nullptr, nullptr) != 0) {
        // refused (an older Windows: WSAEINVAL; a layer that does not know it): not asked again. Not for a connection
        // that ended meanwhile
        const int e = ::WSAGetLastError();
        if (e != WSAENOTCONN && e != WSAENOTSOCK && e != WSAECONNRESET && e != WSAECONNABORTED) s_noTcpInfo.store(true, std::memory_order_relaxed);
        return false;
    }
    return got >= sizeof(*info);
}
} // namespace
#elif defined(Q_OS_LINUX)
namespace {
// [up0-618] struct tcp_info of <linux/tcp.h> as of Linux 6.7, a copy so that older headers build it too: the kernel only
// ever appends to it and fills as much as it has and was asked for (getsockopt's length says how much)
#ifndef TCP_INFO
#define TCP_INFO 11
#endif
struct TcpInfoLinux {
    quint8 state, caState, retransmits, probes, backoff, options, wscale, flags;
    quint32 rto, ato, sndMss, rcvMss;
    quint32 unacked, sacked, lost, retrans, fackets;
    quint32 lastDataSent, lastAckSent, lastDataRecv, lastAckRecv;
    quint32 pmtu, rcvSsthresh, rtt, rttvar, sndSsthresh, sndCwnd, advmss, reordering;
    quint32 rcvRtt, rcvSpace;
    quint32 totalRetrans;
    quint64 pacingRate, maxPacingRate, bytesAcked, bytesReceived;
    quint32 segsOut, segsIn;
    quint32 notsentBytes, minRtt, dataSegsIn, dataSegsOut;
    quint64 deliveryRate;
    quint64 busyTime, rwndLimited, sndbufLimited;
    quint32 delivered, deliveredCe;
    quint64 bytesSent, bytesRetrans;   // tcpi_bytes_retrans: Linux 4.19
    quint32 dsackDups, reordSeen;
    quint32 rcvOoopack;
    quint32 sndWnd;                     // tcpi_snd_wnd: the peer's advertised receive window after scaling, Linux 5.4
    quint32 rcvWnd;
    quint32 rehash;
    quint16 totalRto, totalRtoRecoveries;   // tcpi_total_rto: Linux 6.7
    quint32 totalRtoTime;
};
static_assert(offsetof(TcpInfoLinux, bytesRetrans) == 208 && offsetof(TcpInfoLinux, sndWnd) == 228
                  && offsetof(TcpInfoLinux, totalRto) == 240 && sizeof(TcpInfoLinux) == 248,
              "struct tcp_info as in <linux/tcp.h>");
} // namespace
#endif

namespace {
std::atomic<bool> s_unsentHiddenForTests{false};   // [upwin-617]
}

void setSystemUnsentHiddenForTests(bool hidden) { s_unsentHiddenForTests.store(hidden, std::memory_order_relaxed); }

#ifdef MX_UNSENT_TEST_HOOKS
namespace {
std::function<qint64(const QAbstractSocket *, qint64)> s_unsentModel;   // [stall-618]
}

void setSystemUnsentModelForTests(std::function<qint64(const QAbstractSocket *, qint64)> model) { s_unsentModel = std::move(model); }
#endif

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

namespace {
// the system's own answer for a connected socket (systemUnsent), 0 where it tells nothing
qint64 systemQueued(const QAbstractSocket *s)
{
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
    TcpInfoV0 info;
    return tcpInfo(fd, &info) ? qint64(info.BytesInFlight) : 0;
#else
    Q_UNUSED(fd)
    return 0;
#endif
}
} // namespace

qint64 systemUnsent(const QAbstractSocket *s)
{
    if (!s || s->state() != QAbstractSocket::ConnectedState) return 0;
    if (s_unsentHiddenForTests.load(std::memory_order_relaxed)) return 0;   // [upwin-617] as a system that tells nothing
    const qint64 told = systemQueued(s);
#ifdef MX_UNSENT_TEST_HOOKS
    if (s_unsentModel && told > 0) return s_unsentModel(s, told);   // [stall-618]
#endif
    return told;
}

LinkFigures linkFigures(const QAbstractSocket *s)
{
    LinkFigures out;
    if (!s || s->state() != QAbstractSocket::ConnectedState) return out;
    const qintptr fd = s->socketDescriptor();
    if (fd < 0) return out;
#if defined(Q_OS_WIN)
    TcpInfoV0 info;
    if (!tcpInfo(fd, &info)) return out;
    out.peerWindow = qint64(info.SndWnd);
    out.retransmitted = qint64(info.BytesRetrans);
    out.timeouts = qint64(info.TimeoutEpisodes);
#elif defined(Q_OS_LINUX)
    TcpInfoLinux info = {};
    socklen_t len = sizeof(info);
    if (::getsockopt(int(fd), IPPROTO_TCP, TCP_INFO, &info, &len) != 0) return out;
    const auto has = [len](std::size_t offset, std::size_t size) { return std::size_t(len) >= offset + size; };
    if (has(offsetof(TcpInfoLinux, sndWnd), sizeof(info.sndWnd))) out.peerWindow = qint64(info.sndWnd);
    if (has(offsetof(TcpInfoLinux, bytesRetrans), sizeof(info.bytesRetrans))) out.retransmitted = qint64(info.bytesRetrans);
    if (has(offsetof(TcpInfoLinux, totalRto), sizeof(info.totalRto))) out.timeouts = qint64(info.totalRto);
#else
    Q_UNUSED(fd)
#endif
    return out;
}

QString linkFiguresText(const LinkFigures &now, const LinkFigures &last)
{
    // a count since the line before; less than then (another connection at the same address): all of it
    const auto since = [](qint64 n, qint64 before) { return before >= 0 && before <= n ? n - before : n; };
    QString out;
    if (now.peerWindow >= 0) out += QStringLiteral(", its window %1 KiB").arg(QString::number(now.peerWindow / 1024));
    if (now.retransmitted >= 0) out += QStringLiteral(", sent again %1 KiB").arg(QString::number(since(now.retransmitted, last.retransmitted) / 1024));
    if (now.timeouts >= 0) out += QStringLiteral(", retransmission timeouts %1").arg(QString::number(since(now.timeouts, last.timeouts)));
    return out;
}

} // namespace mx
