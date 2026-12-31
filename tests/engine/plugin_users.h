// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine tests: [eng-1] who uses a node's plugin. An Env whose engine runs on a BtNode's plugin registers here;
// the BtNode tells it before its plugin goes, and the engine is shut down first. A test function or helper that
// returns early (a failed QVERIFY, a timed-out wait) destroys its locals in reverse order: the nodes declared after
// the Env went first and the Env's engine called into a plugin that was gone (SIGSEGV in Download::stopFindSources).
// The real program shuts the engine down before it deletes the plugins (RealCore::shutdown, ~RealCore).
// [i77f-618] The same for a fake TorrentBackend (FakeTorrentBackend): a row that declares it after the Env destroyed it
// first and the Env's shutdown asked it for the word of a torrent that was leaving (leftWord: SIGSEGV)
#pragma once

#include <functional>
#include <iterator>
#include <map>

namespace mx {
class NetworkPlugin;
class TorrentBackend;
}

namespace mx::etest {

// keyed by the plugin (NetworkPlugin *) or the backend (TorrentBackend *) as the engine was given it
using PluginUsers = std::multimap<const void *, std::pair<const void *, std::function<void()>>>;

inline PluginUsers &pluginUsers()
{
    static PluginUsers users;
    return users;
}

// `owner` uses `plugin`: `before` runs before the plugin goes
inline void usePlugin(const NetworkPlugin *plugin, const void *owner, std::function<void()> before)
{
    if (plugin)
        pluginUsers().emplace(plugin, std::make_pair(owner, std::move(before)));
}

// [i77f-618] `owner` uses the backend `backend`: `before` runs before it goes
inline void useBackend(const TorrentBackend *backend, const void *owner, std::function<void()> before)
{
    if (backend)
        pluginUsers().emplace(static_cast<const void *>(backend), std::make_pair(owner, std::move(before)));
}

// `owner` does not use any plugin any more
inline void releasePlugins(const void *owner)
{
    PluginUsers &u = pluginUsers();
    for (auto it = u.begin(); it != u.end();)
        it = it->second.first == owner ? u.erase(it) : std::next(it);
}

// the plugin (or backend) goes: its users let it go first (each callback runs once)
inline void usersLetGo(const void *used)
{
    PluginUsers &u = pluginUsers();
    for (;;) {
        auto it = u.find(used);
        if (it == u.end())
            return;
        std::function<void()> before = std::move(it->second.second);
        u.erase(it);
        if (before)
            before();
    }
}

inline void pluginGoes(const NetworkPlugin *plugin) { usersLetGo(plugin); }

// [i77f-618] the backend goes (FakeTorrentBackend's destructor, before any of its members goes)
inline void backendGoes(const TorrentBackend *backend) { usersLetGo(backend); }

} // namespace mx::etest
