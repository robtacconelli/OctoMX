// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/networks/network_actions.h"

#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

const QList<NetworkTabInfo> &networkTabs()
{
    static const QList<NetworkTabInfo> tabs = {
        {Net::Overlay, "octomx", "wpn"},       {Net::BitTorrent, "bittorrent", "bt"}, {Net::ED2K, "ed2k", "ed2k"},
        {Net::Kad, "kad", "kad"},              {Net::Gnutella, "gnutella", "gnutella"}, {Net::Soulseek, "soulseek", "soulseek"},
        {Net::Ed3k, "ed3k", "ed3k"},           {Net::Rats, "rats", "rats"},           {Net::Web, "web", "web"},
        {Net::Http, "http", "http"},           {Net::Unknown, "i2p", "i2p"},
    };
    return tabs;
}

QString networkTabTitle(Net n)
{
    if (n == Net::Unknown)
        return QStringLiteral("I2P");
    // [ed3k-12] ed3k is a preview: its tab says so (UI_SPEC 8.2), as its page in Settings and its row on Overview
    //: the name of ed3k on its tab of the Networks page: short, a tab has about 70 pixels at 100 % (12 tabs in a row)
    return n == Net::Ed3k ? NetworkTab::tr("ed3k (preview)") : netName(n);
}

NetworkActions networkActions(Net n)
{
    using A = NetworkActions;
    switch (n) {
    // [6.13] View Server Messages: what a network's servers (or its own log) said, for every network but I2P
    case Net::Overlay: return {A::Add | A::Edit | A::Remove | A::ConnectRow | A::DisconnectRow | A::Messages, 6699};
    case Net::BitTorrent: return {A::Add | A::Edit | A::Remove | A::ConnectRow | A::Messages, 6881};
    case Net::ED2K:
        return {A::Add | A::Edit | A::Remove | A::ConnectRow | A::DisconnectRow | A::FindList | A::ImportList | A::ExportList | A::Messages, 4661};
    case Net::Kad: return {A::Add | A::Edit | A::Remove | A::ConnectRow | A::Messages, 4672};
    case Net::Gnutella: return {A::Add | A::Edit | A::Remove | A::ConnectRow | A::DisconnectRow | A::Messages, 6346};
    case Net::Soulseek: return {A::ConnectRow | A::DisconnectRow | A::Messages, 0};
    case Net::Ed3k: return {A::Add | A::AddByLink | A::Remove | A::ImportList | A::Messages, 0};
    case Net::Rats: return {A::DisconnectRow | A::Messages, 0};
    case Net::Web: return {A::Remove | A::ConnectRow | A::DisconnectRow | A::SwitchWords | A::Messages, 0};
    case Net::Http: return {A::Messages, 0};
    default: return {};
    }
}

bool rowCan(Net n, NetworkActions::Action a, const ServerEntry &e)
{
    if (!networkActions(n).can(a) || e.id.isEmpty())
        return false;
    const bool up = e.state == ConnState::Connected || e.state == ConnState::Connecting;
    switch (a) {
    case NetworkActions::Edit:
    case NetworkActions::Remove:
        // the rows the user (or the program's own list) put there; the others are nodes met on the network
        return n == Net::Overlay || n == Net::Kad || n == Net::Web || n == Net::Ed3k ? e.isStatic : true;
    case NetworkActions::ConnectRow:
        // a node is only asked (Kad, BitTorrent): that works in every state; a linked OctoMX user is there already
        return n == Net::Kad || n == Net::BitTorrent || n == Net::ED2K || n == Net::Web ? true : e.state != ConnState::Connected;
    case NetworkActions::DisconnectRow:
        return n == Net::Web ? e.state != ConnState::Disconnected : up;
    default:
        return true;
    }
}

} // namespace mx::ui
