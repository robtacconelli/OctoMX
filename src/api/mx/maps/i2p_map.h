// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of I2P (docs/designs/network-maps/i2p.md), MapId::I2p. Shared by I2p (src/api/i2p_map.cpp), the
// demo core and the tab's view.
//
// The figures are numbers the router tells about itself. No other router is named anywhere: the router of OctoMX does
// not tell which ones it uses, and nothing here could carry it.
// MapNode: an address inside I2P ("....i2p") this program uses. A contact comes from the plugins
// (NetworkPlugin::mapI2pContacts, put in by NetworkManager::i2pMap()), a tracker from the settings (I2p::networkMap());
// both admit only addresses inside I2P. No row has a user's name.
#pragma once

#include <QtCore/QString>

#include "mx/map_detail.h"

namespace mx::i2pmap {

enum class Kind : quint8 {
    None = 0,
    Contact,           // a user of the OctoMX network linked over I2P
    Tracker,           // a tracker inside I2P the user's settings name: whether it was asked, and answers, is not known here
};

struct Node {                                  // MapNode::detail
    Kind   kind = Kind::None;
    bool   inbound = false;                    // a contact: it opened the link
    qint64 linkedSince = 0;                    // a contact
    MX_MAP_FIELDS(Node, kind, inbound, linkedSince)
};

enum class Reach : quint8 { NotKnown = 0, Open, Firewalled, Proxy };

// a line of the router (src/i2p_router/state_line.h writes it): "state routers=812 in=6 out=6 transit=14 online=1
// clock=ok net=firewalled down=9000 up=8000 passed=123456". -1: the line does not say it (an older router), or says
// something that is no number
struct Router {
    qint64 routers = -1;                       // other routers it knows
    qint64 tunnelsIn = -1;                     // to this computer, those the router keeps for itself included
    qint64 tunnelsOut = -1;                    // from this computer
    qint64 transit = -1;                       // tunnels of others that pass through this router
    qint64 downBytesPerSecond = -1, upBytesPerSecond = -1;
    qint64 passedBytes = -1;                   // of others, passed on since the router started
    Reach  reach = Reach::NotKnown;
    static Router fromLine(const QString &line);
    MX_MAP_FIELDS(Router, routers, tunnelsIn, tunnelsOut, transit, downBytesPerSecond, upBytesPerSecond, passedBytes, reach)
};

struct Figures {                               // NetworkMap::detail, always there
    bool   ownRouter = false;                  // the user's own router, which tells none of the others
    Router router;                             // all -1 while it does not run
    MX_MAP_FIELDS(Figures, ownRouter, router)
};

// MapCounter::key, all of them levels
enum class Counter : quint8 { None = 0, Routers, TunnelsIn, TunnelsOut, Transit };

} // namespace mx::i2pmap
