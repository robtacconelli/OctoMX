// SPDX-License-Identifier: GPL-3.0-or-later
// [i2p-1] see client_check.h
#include "client_check.h"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <vector>
#elif defined(__APPLE__)
#include <libproc.h>
#include <netinet/in.h>
#include <sys/proc_info.h>
#include <unistd.h>
#include <vector>
#else
#include <cstdio>
#include <dirent.h>
#include <string>
#include <unistd.h>
#endif

namespace clientcheck {

#if defined(_WIN32)
namespace {
DWORD parentPid()
{
    static const DWORD pid = [] {
        DWORD found = 0;
        const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return found;
        PROCESSENTRY32 e{};
        e.dwSize = sizeof(e);
        for (BOOL ok = Process32First(snap, &e); ok; ok = Process32Next(snap, &e))
            if (e.th32ProcessID == GetCurrentProcessId()) {
                found = e.th32ParentProcessID;
                break;
            }
        CloseHandle(snap);
        return found;
    }();
    return pid;
}
} // namespace

bool fromParent(uint16_t clientPort, uint16_t samPort)
{
    const DWORD parent = parentPid();
    if (!parent) return false;
    std::vector<char> buf;
    DWORD size = 0;
    DWORD r = ERROR_INSUFFICIENT_BUFFER;
    for (int i = 0; i < 4 && r == ERROR_INSUFFICIENT_BUFFER; ++i) {
        buf.resize(size + 4096);
        size = DWORD(buf.size());
        r = GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    }
    if (r != NO_ERROR) return false;
    const auto *t = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID *>(buf.data());
    for (DWORD i = 0; i < t->dwNumEntries; ++i) {
        const MIB_TCPROW_OWNER_PID &row = t->table[i];
        if (row.dwLocalAddr == htonl(INADDR_LOOPBACK) && row.dwRemoteAddr == htonl(INADDR_LOOPBACK)
            && ntohs(u_short(row.dwLocalPort)) == clientPort && ntohs(u_short(row.dwRemotePort)) == samPort)
            return row.dwOwningPid == parent;
    }
    return false;
}

#elif defined(__APPLE__)
bool fromParent(uint16_t clientPort, uint16_t samPort)
{
    const pid_t parent = getppid();
    if (parent <= 1) return false;
    const int bytes = proc_pidinfo(parent, PROC_PIDLISTFDS, 0, nullptr, 0);
    if (bytes <= 0) return false;
    std::vector<proc_fdinfo> fds(size_t(bytes) / sizeof(proc_fdinfo) + 16);
    const int got = proc_pidinfo(parent, PROC_PIDLISTFDS, 0, fds.data(), int(fds.size() * sizeof(proc_fdinfo)));
    if (got <= 0) return false;
    for (size_t i = 0; i < size_t(got) / sizeof(proc_fdinfo); ++i) {
        if (fds[i].proc_fdtype != PROX_FDTYPE_SOCKET) continue;
        socket_fdinfo si{};
        if (proc_pidfdinfo(parent, fds[i].proc_fd, PROC_PIDFDSOCKETINFO, &si, sizeof(si)) != int(sizeof(si))) continue;
        if (si.psi.soi_kind != SOCKINFO_TCP) continue;
        const in_sockinfo &in = si.psi.soi_proto.pri_tcp.tcpsi_ini;
        if (!(in.insi_vflag & INI_IPV4) || in.insi_laddr.ina_46.i46a_addr4.s_addr != htonl(INADDR_LOOPBACK)
            || in.insi_faddr.ina_46.i46a_addr4.s_addr != htonl(INADDR_LOOPBACK))
            continue;
        if (ntohs(uint16_t(in.insi_lport)) == clientPort && ntohs(uint16_t(in.insi_fport)) == samPort) return true;
    }
    return false;
}

#else
namespace {
// the socket's inode in /proc/net/tcp: the line of the client's end (local = 127.0.0.1:clientPort, remote =
// 127.0.0.1:samPort). The kernel writes the addresses as the hex of their bytes in memory: 127.0.0.1 is 0100007F
constexpr unsigned kLoopback = 0x0100007F;
unsigned long inodeOf(uint16_t clientPort, uint16_t samPort)
{
    FILE *f = std::fopen("/proc/net/tcp", "r");
    if (!f) return 0;
    char line[512];
    unsigned long found = 0;
    if (std::fgets(line, sizeof(line), f)) {   // the heading
        while (!found && std::fgets(line, sizeof(line), f)) {
            unsigned la = 0, lp = 0, ra = 0, rp = 0;
            unsigned long inode = 0;
            if (std::sscanf(line, " %*d: %8X:%4X %8X:%4X %*X %*X:%*X %*X:%*X %*X %*u %*u %lu", &la, &lp, &ra, &rp, &inode) == 5
                && la == kLoopback && ra == kLoopback && lp == clientPort && rp == samPort && inode)
                found = inode;
        }
    }
    std::fclose(f);
    return found;
}
} // namespace

bool fromParent(uint16_t clientPort, uint16_t samPort)
{
    const pid_t parent = getppid();
    const unsigned long inode = inodeOf(clientPort, samPort);
    if (parent <= 1 || !inode) return false;
    const std::string dir = "/proc/" + std::to_string(parent) + "/fd";
    const std::string want = "socket:[" + std::to_string(inode) + "]";
    DIR *d = opendir(dir.c_str());
    if (!d) return false;
    bool yes = false;
    while (dirent *e = readdir(d)) {
        char target[64];
        const ssize_t n = readlink((dir + "/" + e->d_name).c_str(), target, sizeof(target) - 1);
        if (n > 0 && std::string(target, size_t(n)) == want) {
            yes = true;
            break;
        }
    }
    closedir(d);
    return yes;
}
#endif

} // namespace clientcheck
