// SPDX-License-Identifier: GPL-3.0-or-later
#include "mock/maps/demo_maps.h"

#include "mock/mock_data.h"

namespace mx::mock {

DemoNetwork demoNetwork(MapId m)
{
    if (m == MapId::I2p) return demoI2p();
    switch (netOf(m)) {
    case Net::Overlay: return demoOctomx();
    case Net::BitTorrent: return demoBittorrent();
    case Net::ED2K: return demoEd2k();
    case Net::Kad: return demoKad();
    case Net::Gnutella: return demoGnutella();
    case Net::Soulseek: return demoSoulseek();
    case Net::Ed3k: return demoEd3k();
    case Net::Rats: return demoRats();
    case Net::Web: return demoWeb();
    case Net::Http: return demoHttp();
    case Net::Unknown: break;
    }
    return {};
}

QList<NetworkStatus> demoNetworks()
{
    QList<NetworkStatus> l = networks();
    for (Net n : {Net::Soulseek, Net::Ed3k, Net::Rats})
        if (auto st = demoNetwork(mapIdOf(n)).status) {
            st->net = n;
            l << *st;
        }
    return l;
}

} // namespace mx::mock
