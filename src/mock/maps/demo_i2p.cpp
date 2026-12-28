// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Demo core: the tab "I2P" of the Networks page. All data is invented: the addresses inside I2P are hashes of
// words, times are counted from `now`. The router of the demo started 54 minutes ago.
#include "mock/maps/demo_maps.h"

#include "mx/maps/i2p_map.h"

#include <QtCore/QCryptographicHash>

#include <cmath>

namespace mx::mock {

namespace {
QString inventedAddress(const QByteArray &word)
{
    static const char abc[] = "abcdefghijklmnopqrstuvwxyz234567";
    const QByteArray h = QCryptographicHash::hash("octomx demo " + word, QCryptographicHash::Sha256)
                       + QCryptographicHash::hash("octomx demo again " + word, QCryptographicHash::Sha256);
    QString s;
    for (int i = 0; i < 52; ++i) s += QLatin1Char(abc[quint8(h.at(i)) & 31]);
    return s + QStringLiteral(".b32.i2p");
}

constexpr int kSteps = 360, kStart = 36;     // one hour in steps of 10 seconds; the router started at kStart

// the figures `i` steps after the hour began; -1: the router did not run
qint64 value(i2pmap::Counter c, int i)
{
    using C = i2pmap::Counter;
    if (i < kStart) return -1;
    const double t = i - kStart;
    const double wave = std::sin(t / 17.0) + std::sin(t / 7.3 + 1.0) / 2;
    if (c == C::Routers) return 78 + qint64(1160 * (1 - std::exp(-t / 85.0)) + 6 * wave);
    if (c == C::Transit) return t < 60 ? 0 : qint64(23 * (1 - std::exp(-(t - 60) / 90.0)) + 2 * wave + 0.5);
    const double full = c == C::TunnelsIn ? 9 : 11;
    return qMax<qint64>(0, qint64(full * (1 - std::exp(-t / 14.0)) + (c == C::TunnelsIn ? wave : -wave) + 0.5));
}

NetworkMap demoMap(qint64 now)
{
    using C = i2pmap::Counter;
    NetworkMap m;
    i2pmap::Figures f;
    f.router.routers = value(C::Routers, kSteps - 1);
    f.router.tunnelsIn = value(C::TunnelsIn, kSteps - 1);
    f.router.tunnelsOut = value(C::TunnelsOut, kSteps - 1);
    f.router.transit = value(C::Transit, kSteps - 1);
    f.router.reach = i2pmap::Reach::Firewalled;
    f.router.downBytesPerSecond = 21400;
    f.router.upBytesPerSecond = 17900;
    f.router.passedBytes = 38200000;
    m.detail = f;
    const struct { const char *word; bool inbound; int minutes; } contacts[] = {
        {"one", false, 49}, {"two", false, 47}, {"three", true, 31}, {"four", false, 22}, {"five", true, 4}};
    for (const auto &c : contacts) {
        MapNode n;
        n.address = inventedAddress(c.word);
        // [maps-618] an id as the network has it (a hash of the address), not the address
        n.id = QString::fromLatin1(QCryptographicHash::hash(n.address.toLatin1(), QCryptographicHash::Sha1).toHex());
        i2pmap::Node d;
        d.kind = i2pmap::Kind::Contact;
        d.inbound = c.inbound;
        d.linkedSince = now - c.minutes * qint64(60000);
        n.detail = d;
        m.nodes << n;
    }
    for (const char *word : {"tracker one", "tracker two", "tracker three"}) {
        MapNode n;
        n.address = inventedAddress(word);
        n.id = QStringLiteral("tracker ") + n.address;
        i2pmap::Node d;
        d.kind = i2pmap::Kind::Tracker;
        n.detail = d;
        m.nodes << n;
    }
    return m;
}

MapHistory demoHistory(qint64 now)
{
    using C = i2pmap::Counter;
    MapHistory h;
    for (const C c : {C::Routers, C::TunnelsIn, C::TunnelsOut, C::Transit})
        for (int i = 0; i < kSteps; ++i) h.series[int(c)] << value(c, i);
    return h;
}
} // namespace

DemoNetwork demoI2p()
{
    DemoNetwork d;
    d.map = demoMap;
    d.history = demoHistory;
    return d;
}

} // namespace mx::mock
