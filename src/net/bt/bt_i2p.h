// SPDX-License-Identifier: GPL-3.0-or-later
// [i2p-1] BitTorrent over I2P. Private to mxnet_bt.
//
// "Also" torrents live in the normal session, which gets the SAM bridge. "Only" torrents live in a
// session of their own (a second BtPlugin, dataDir/i2p) that has no listen socket, no DHT, no LSD, no
// port mapping and blocks every IP address; web requests that are not I2P go to a proxy that does not exist; its torrents
// carry libtorrent's i2p flag, which refuses clearnet peers, trackers, web seeds and PEX as well.
#pragma once

#include "bt_common.h"

namespace mx {
namespace bt {

bool isI2pTracker(const std::string &url);
// What makeSettingsPack() made, changed for the session's part in I2P.
void applyI2pSettings(lt::settings_pack &p, const Config &c);
// Before a torrent is added (new, or restored): what its mode allows.
void prepareI2p(lt::add_torrent_params &atp, const Config &c, const Record &rec);

} // namespace bt
} // namespace mx
