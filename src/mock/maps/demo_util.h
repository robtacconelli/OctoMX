// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-2] What every demo map draws from (demo_<network>.cpp): one source of numbers that gives the same numbers on
// every system, and addresses of the ranges for documentation only (RFC 5737: 192.0.2.0/24, 198.51.100.0/24,
// 203.0.113.0/24; RFC 3849: 2001:db8::/32). A demo map holds no other address and no real host name.
#pragma once

#include <QtCore/QString>

#include <random>

namespace mx::mock::demo {

// std::mt19937 is the same everywhere; std::uniform_int_distribution is not, so the numbers are cut by hand
struct Dice {
    std::mt19937 gen;
    explicit Dice(quint32 seed) : gen(seed) {}
    quint32 next() { return quint32(gen()); }
    int below(int n) { return n > 0 ? int(next() % quint32(n)) : 0; }   // 0 to n - 1; 0 for n <= 0
    bool chance(int percent) { return below(100) < percent; }
};

// the i-th host of the three IPv4 ranges for documentation, in turn: 192.0.2.1, 198.51.100.1, 203.0.113.1,
// 192.0.2.2, ... up to .254 of each (762 hosts, then from the start again)
inline QString docHost(int i)
{
    static const char *const nets[] = {"192.0.2.", "198.51.100.", "203.0.113."};
    const int n = i < 0 ? -i : i;
    return QLatin1String(nets[n % 3]) + QString::number(1 + n / 3 % 254);
}
inline QString docAddress(int i, int port) { return docHost(i) + QLatin1Char(':') + QString::number(port); }
// the i-th host of 2001:db8::/32, written as in a list of servers: "[2001:db8:1::2a]:6881"
inline QString docAddress6(int i, int port)
{
    const int n = i < 0 ? -i : i;
    return QStringLiteral("[2001:db8:%1::%2]:%3").arg(QString::number(1 + n / 4096 % 4096, 16), QString::number(1 + n % 4096, 16),
                                                        QString::number(port));
}

} // namespace mx::mock::demo
