// SPDX-License-Identifier: GPL-3.0-or-later
// [i2p-1] Records every address this process connects or sends to and every host name it looks up
// (Linux: the C library's functions are replaced by the test program's own, which call them).
#pragma once

#include <QtCore/QMutex>
#include <QtCore/QStringList>

#if defined(__linux__) && defined(__GLIBC__)
#define MX_NET_RECORD 1
#include <arpa/inet.h>
#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace netrecord {

inline QMutex &mutex() { static QMutex *m = new QMutex; return *m; }
inline QStringList &list() { static QStringList *l = new QStringList; return *l; }
// what is meant for another computer is recorded and not sent (a test may not talk to the owner's router)
inline bool &hold() { static bool h = false; return h; }
inline void clear() { QMutexLocker l(&mutex()); list().clear(); }
inline QStringList all() { QMutexLocker l(&mutex()); return list(); }
inline void add(const QString &s) { QMutexLocker l(&mutex()); if (!list().contains(s)) list() << s; }
// what left this computer, or would have: everything but 127.0.0.1 on one of these ports
inline QStringList except(const QList<int> &ports)
{
    QStringList out;
    for (const QString &s : all()) {
        bool ok = false;
        for (int p : ports) ok = ok || s == QStringLiteral("127.0.0.1:%1").arg(p);
        if (!ok) out << s;
    }
    return out;
}

#ifdef MX_NET_RECORD
inline void addAddress(const sockaddr *a)
{
    char t[INET6_ADDRSTRLEN] = {};
    if (!a) return;
    if (a->sa_family == AF_INET) {
        const auto *i = reinterpret_cast<const sockaddr_in *>(a);
        inet_ntop(AF_INET, &i->sin_addr, t, sizeof t);
        add(QStringLiteral("%1:%2").arg(QString::fromLatin1(t)).arg(ntohs(i->sin_port)));
    } else if (a->sa_family == AF_INET6) {
        const auto *i = reinterpret_cast<const sockaddr_in6 *>(a);
        inet_ntop(AF_INET6, &i->sin6_addr, t, sizeof t);
        QString s = QString::fromLatin1(t);
        if (s.startsWith(QLatin1String("::ffff:"))) s = s.mid(7);
        add(QStringLiteral("%1:%2").arg(s).arg(ntohs(i->sin6_port)));
    }
}
inline bool away(const sockaddr *a)
{
    if (!hold() || !a || a->sa_family != AF_INET) return false;
    return (ntohl(reinterpret_cast<const sockaddr_in *>(a)->sin_addr.s_addr) >> 24) != 127;
}
template <class F> F real(const char *name) { return reinterpret_cast<F>(dlsym(RTLD_NEXT, name)); }
#endif

} // namespace netrecord

#ifdef MX_NET_RECORD
extern "C" {
__attribute__((visibility("default"))) int connect(int s, const sockaddr *a, socklen_t n)
{
    static auto f = netrecord::real<int (*)(int, const sockaddr *, socklen_t)>("connect");
    netrecord::addAddress(a);
    return f(s, a, n);
}
__attribute__((visibility("default"))) ssize_t sendto(int s, const void *b, size_t l, int fl, const sockaddr *a, socklen_t n)
{
    static auto f = netrecord::real<ssize_t (*)(int, const void *, size_t, int, const sockaddr *, socklen_t)>("sendto");
    netrecord::addAddress(a);
    if (netrecord::away(a)) return ssize_t(l);
    return f(s, b, l, fl, a, n);
}
__attribute__((visibility("default"))) ssize_t sendmsg(int s, const msghdr *m, int fl)
{
    static auto f = netrecord::real<ssize_t (*)(int, const msghdr *, int)>("sendmsg");
    if (m && m->msg_namelen) {
        netrecord::addAddress(static_cast<const sockaddr *>(m->msg_name));
        if (netrecord::away(static_cast<const sockaddr *>(m->msg_name))) return m->msg_iovlen ? ssize_t(m->msg_iov[0].iov_len) : 0;
    }
    return f(s, m, fl);
}
__attribute__((visibility("default"))) int sendmmsg(int s, mmsghdr *v, unsigned n, int fl)
{
    static auto f = netrecord::real<int (*)(int, mmsghdr *, unsigned, int)>("sendmmsg");
    for (unsigned i = 0; i < n; ++i)
        if (v[i].msg_hdr.msg_namelen) netrecord::addAddress(static_cast<const sockaddr *>(v[i].msg_hdr.msg_name));
    return f(s, v, n, fl);
}
__attribute__((visibility("default"))) int getaddrinfo(const char *host, const char *service, const addrinfo *hints, addrinfo **res)
{
    static auto f = netrecord::real<int (*)(const char *, const char *, const addrinfo *, addrinfo **)>("getaddrinfo");
    if (host && qstrcmp(host, "localhost") != 0) {
        in6_addr t;
        if (inet_pton(AF_INET, host, &t) != 1 && inet_pton(AF_INET6, host, &t) != 1) netrecord::add(QStringLiteral("DNS ") + QString::fromLocal8Bit(host));
    }
    return f(host, service, hints, res);
}
}
#endif
