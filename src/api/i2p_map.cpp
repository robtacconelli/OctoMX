// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of I2P (docs/designs/network-maps/i2p.md): what the router of OctoMX tells every second, the
// trackers inside I2P of the settings, and the counters of the last hour. Read from memory: the router is asked
// nothing, it reports by itself.
// [maps-618] Typed (mx/maps/i2p_map.h). The contacts of the networks inside I2P are no longer handed in here:
// NetworkManager::i2pMap() adds those of every plugin (NetworkPlugin::mapI2pContacts).
#include "mx/i2p.h"

#include "mx/network_map.h"
#include "mx/services.h"
#include "mx/settings_keys.h"

#include <QtCore/QSet>
#include <QtCore/QUrl>

namespace mx {

namespace i2pmap {
Router Router::fromLine(const QString &line)
{
    constexpr qsizetype kLongest = 1000;      // the router's own are below 200
    Router f;
    if (line.size() > kLongest) return f;
    const QStringList words = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (words.value(0) != QLatin1String("state")) return f;
    const struct { QLatin1String name; qint64 *to; } numbers[] = {
        {QLatin1String("routers"), &f.routers},        {QLatin1String("in"), &f.tunnelsIn},
        {QLatin1String("out"), &f.tunnelsOut},         {QLatin1String("transit"), &f.transit},
        {QLatin1String("down"), &f.downBytesPerSecond}, {QLatin1String("up"), &f.upBytesPerSecond},
        {QLatin1String("passed"), &f.passedBytes},
    };
    for (const QString &w : words) {
        const qsizetype at = w.indexOf(QLatin1Char('='));
        if (at < 0) continue;
        const QStringView name = QStringView(w).left(at), value = QStringView(w).mid(at + 1);
        if (name == QLatin1String("net"))
            f.reach = value == QLatin1String("ok") ? Reach::Open : value == QLatin1String("firewalled") ? Reach::Firewalled
                    : value == QLatin1String("proxy") ? Reach::Proxy : Reach::NotKnown;
        for (const auto &n : numbers) {
            if (name != n.name) continue;
            bool ok = false;
            const qint64 v = value.toLongLong(&ok);
            *n.to = ok && v >= 0 ? v : -1;
        }
    }
    return f;
}
} // namespace i2pmap

bool I2p::hasMap() const { return true; }

NetworkMap I2p::networkMap() const
{
    NetworkMap map;
    i2pmap::Figures f;
    f.ownRouter = !m_settings->s(keys::i2p::OwnRouter).trimmed().isEmpty();
    f.router = m_router;                      // all -1 while the router of OctoMX does not run
    map.detail = f;
    // only addresses inside I2P: an open one never stands in this list, whatever the settings say
    QSet<QString> seen;
    for (const QString &t : m_settings->sl(keys::i2p::Trackers)) {
        MapNode n;
        n.address = mapText(QUrl(t.trimmed()).host());
        n.id = QStringLiteral("tracker ") + n.address;
        if (!n.address.endsWith(QLatin1String(".i2p"), Qt::CaseInsensitive) || seen.contains(n.id)) continue;
        seen.insert(n.id);
        i2pmap::Node d;
        d.kind = i2pmap::Kind::Tracker;
        n.detail = d;
        if (map.nodes.size() < kMapMaxNodes) map.nodes << n;
        else ++map.nodesLeftOut;
    }
    return map;
}

QList<MapCounter> I2p::mapCounters() const
{
    using C = i2pmap::Counter;
    QList<MapCounter> l;
    const auto level = [&l](C key, qint64 v) {
        if (v >= 0) l << mapCounter(key, v, true);
    };
    level(C::Routers, m_router.routers);
    level(C::TunnelsIn, m_router.tunnelsIn);
    level(C::TunnelsOut, m_router.tunnelsOut);
    level(C::Transit, m_router.transit);
    return l;                                 // nothing told: a gap in the chart
}

} // namespace mx
