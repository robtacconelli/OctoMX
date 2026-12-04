// SPDX-License-Identifier: GPL-3.0-or-later
// The Soulseek network (Net::Soulseek). Capabilities: CanSearch, CanFetchRanges, CanServe, CanBrowse,
// and private messages (the plugin is also a mx::ChatBackend without rooms, so it does not claim
// CanChat). Off until the user has entered a user name and a password and logged in.
#pragma once

class QObject;

namespace mx {
class NetworkPlugin;
NetworkPlugin *createSoulseekPlugin(QObject *parent = nullptr);
}
