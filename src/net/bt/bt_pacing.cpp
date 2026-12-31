// SPDX-License-Identifier: GPL-3.0-or-later
#include "bt_pacing.h"
#include "bt_common.h"

#include <algorithm>

#include <libtorrent/aux_/peer_connection.hpp>
#include <libtorrent/aux_/torrent.hpp>
#include <libtorrent/extensions.hpp>
#include <libtorrent/peer_connection_handle.hpp>
#include <libtorrent/torrent_handle.hpp>

namespace lt = libtorrent;

namespace mx {
namespace bt {

int pacedQueueBlocks(int downBps, int peers, int maxBlocks, double inflightSec)
{
    if (downBps <= 0) return -1;
    const double bytes = inflightSec * double(downBps) / double(std::max(1, peers));
    return std::clamp(int(bytes / kBlockBytes + 0.5), kMinQueueBlocks, std::max(kMinQueueBlocks, maxBlocks));
}

double adaptInflight(double inflightSec, double rateBps, double budgetBps)
{
    if (budgetBps <= 0) return kInflightSec;
    if (rateBps < 0.93 * budgetBps) inflightSec *= 1.25;         // under the budget: longer pipe
    else if (rateBps >= 0.97 * budgetBps) inflightSec *= 0.93;   // at the budget: the shortest that still fills
    return std::clamp(inflightSec, kInflightMinSec, kInflightMaxSec);
}

int pacedSendBuffer(int upBps, int peers, int maxBytes)
{
    if (upBps <= 0) return -1;
    const double bytes = kInflightSec * double(upBps) / double(std::max(1, peers));
    return std::clamp(int(bytes), kBlockBytes, std::max(kBlockBytes, maxBytes));
}

namespace {

class PacingPeer final : public lt::peer_plugin {
public:
    PacingPeer(lt::peer_connection_handle h, std::shared_ptr<PacingState> st) : m_h(std::move(h)), m_st(std::move(st)) {}
    // every received block and every second (cheap: a few integer reads and one store)
    bool on_piece(lt::peer_request const &, lt::span<char const>) override { apply(); return false; }
    void tick() override { apply(); }
    bool on_extension_handshake(lt::bdecode_node const &) override { apply(); return true; }

private:
    void apply()
    {
        const auto pc = m_h.native_handle();
        if (!pc) return;
        const int now = pc->max_out_request_queue();
        if (now != m_set) m_orig = now;   // libtorrent (or the peer's reqq) set it: that is the default
        const int blocks = pacedQueueBlocks(m_st->downBps.load(std::memory_order_relaxed),
                                            m_st->downPeers.load(std::memory_order_relaxed), m_orig,
                                            m_st->inflightMs.load(std::memory_order_relaxed) / 1000.0);
        const int want = blocks < 0 ? m_orig : blocks;   // no limit: back to what it had
        if (want != now) pc->max_out_request_queue(want);
        m_set = want;
    }

    lt::peer_connection_handle m_h;
    std::shared_ptr<PacingState> m_st;
    int m_orig = 500;
    int m_set = -1;
};

class PacingTorrent final : public lt::torrent_plugin {
public:
    explicit PacingTorrent(std::shared_ptr<PacingState> st) : m_st(std::move(st)) {}
    std::shared_ptr<lt::peer_plugin> new_connection(lt::peer_connection_handle const &h) override
    {
        if (h.type() != lt::connection_type::bittorrent) return {};   // web seeds keep their pipeline
        return std::make_shared<PacingPeer>(h, m_st);
    }

private:
    std::shared_ptr<PacingState> m_st;
};

class PacingPlugin final : public lt::plugin {
public:
    explicit PacingPlugin(std::shared_ptr<PacingState> st) : m_st(std::move(st)) {}
    std::shared_ptr<lt::torrent_plugin> new_torrent(lt::torrent_handle const &, lt::client_data_t) override
    {
        return std::make_shared<PacingTorrent>(m_st);
    }

private:
    std::shared_ptr<PacingState> m_st;
};

// [find-612] A torrent held for its names that has its metadata and wants no file yet: libtorrent takes it for finished only
// because of the hold (not a seed, every file at priority 0). A torrent that is finished for real, or kept for a stream or
// for pieces of other networks, has a file it wants or every piece: it is never this
bool onlyHeldForNames(const lt::aux::torrent &t)
{
    if (!t.valid_metadata() || t.is_seed())
        return false;
    lt::aux::vector<lt::download_priority_t, lt::file_index_t> prio;
    t.file_priorities(&prio);
    return std::none_of(prio.begin(), prio.end(), [](lt::download_priority_t p) { return p > lt::dont_download; });
}

// [find-612] the fresh fast reconnects of one torrent in NamesWait (NamesWaitTorrent; libtorrent's network thread only)
struct NamesRenewals {
    int left = kNamesRenewals;
    // the peer and its address: looked up in the torrent's list of peers by the address before use, never dereferenced as is
    std::vector<std::pair<lt::aux::torrent_peer *, lt::address>> pending;
    ClosedSources closedWhileFinished;   // [flakes-618]
};

// [flakes-618] libtorrent's wait before it dials a peer it was connected to again
std::chrono::seconds reconnectWait(const lt::aux::torrent &t)
{
    return std::chrono::seconds(qMax(1, t.settings().get_int(lt::settings_pack::min_reconnect_time)));
}

// [iss-12] see NamesWait
class NamesWaitPeer final : public lt::peer_plugin {
public:
    NamesWaitPeer(lt::peer_connection_handle h, std::shared_ptr<NamesWait> w, std::shared_ptr<NamesRenewals> r)
        : m_h(std::move(h)), m_w(std::move(w)), m_r(std::move(r)) {}
    void on_disconnect(lt::error_code const &) override
    {
        const auto pc = m_h.native_handle();
        if (!pc) return;
        const auto t = pc->associated_torrent().lock();
        if (!t)
            return;
        if (lt::aux::torrent_peer *pi = pc->peer_info_struct(); pi && t->is_finished() && !t->is_seed())
            m_r->closedWhileFinished.closed(pi, pi->address(), ClosedSources::Clock::now(), reconnectWait(*t));   // [flakes-618] see wakeClosed
        if (!m_w->has(t->info_hash()))
            return;
        // [find-612] libtorrent's two fast reconnects of the peer are spent (an encrypted handshake of ours takes one): a
        // connection that came this far and ended while the torrent only waits for its names gets a fresh one, by the
        // torrent's next tick (NamesWaitTorrent::tick)
        lt::aux::torrent_peer *pi = pc->peer_info_struct();
        if (pi && pi->fast_reconnects > 1 && m_r->left > 0 && !pc->is_connecting() && !pc->in_handshake() && onlyHeldForNames(*t)) {
            if (std::none_of(m_r->pending.begin(), m_r->pending.end(), [pi](const auto &p) { return p.first == pi; }))
                m_r->pending.emplace_back(pi, pi->address());
            return;
        }
        pc->fast_reconnect(true);   // before libtorrent notes the end of the connection
    }

private:
    lt::peer_connection_handle m_h;
    std::shared_ptr<NamesWait> m_w;
    std::shared_ptr<NamesRenewals> m_r;
};

class NamesWaitTorrent final : public lt::torrent_plugin {
public:
    NamesWaitTorrent(std::weak_ptr<lt::aux::torrent> t, std::shared_ptr<NamesWait> w) : m_t(std::move(t)), m_w(std::move(w)) {}
    std::shared_ptr<lt::peer_plugin> new_connection(lt::peer_connection_handle const &h) override
    {
        if (h.type() != lt::connection_type::bittorrent) return {};
        return std::make_shared<NamesWaitPeer>(h, m_w, m_r);
    }
    // [find-612] once a second: each peer noted by on_disconnect may be dialled again at once (libtorrent's own mark is
    // used up: its time since the last connection is forgotten), kNamesRenewals in all for the torrent, then libtorrent's
    // rule holds again (min_reconnect_time)
    void tick() override
    {
        wakeClosed();
        if (m_r->pending.empty())
            return;
        auto pending = std::move(m_r->pending);
        m_r->pending.clear();
        const auto t = m_t.lock();
        if (!t || !m_w->has(t->info_hash()))
            return;
        for (const auto &[want, addr] : pending) {
            if (m_r->left <= 0)
                break;
            const auto range = t->find_peers(addr);
            for (auto it = range.first; it != range.second; ++it) {
                if (*it != want || (*it)->connection)
                    continue;
                (*it)->last_connected = 0;
                --m_r->left;
                qCInfo(lcBt) << "torrent waits for its names: a source that closed may be dialled again at once,"
                             << int(kNamesRenewals - m_r->left) << "of" << int(kNamesRenewals);
            }
        }
    }

private:
    // [flakes-618] A torrent that downloads again after it was finished for libtorrent without being a seed (its names
    // held, a drop of a file that goes holding that file's pieces, pieces reserved for other networks, files ticked
    // again): a source whose connection ended meanwhile (it closed the upload-only connection, or libtorrent closed it
    // as redundant) was dialled again only min_reconnect_time (60 s) later, and was often the only one. A file unticked
    // while the torrent ran: the drop held its pieces, the torrent was finished, its seed closed, and the piece the file
    // shared with a wanted one came 59 s later (tst_engine_widen untickedFragmentsGo(chosen) waits 60 s for a part of
    // file 0, 120 s for the completion: 2 failures in 20 runs). libtorrent itself forgets that time for every peer when
    // a torrent leaves upload mode; so do we for those
    // peers, once the torrent wants pieces again (one that failed to connect keeps libtorrent's wait)
    void wakeClosed()
    {
        if (m_r->closedWhileFinished.empty())
            return;
        const auto t = m_t.lock();
        if (!t) {
            m_r->closedWhileFinished.clear();
            return;
        }
        if (t->is_finished())
            return;   // still finished: kept for when it downloads
        const auto now = ClosedSources::Clock::now();
        int woken = 0;
        for (const ClosedSources::Source &p : m_r->closedWhileFinished.take(now, reconnectWait(*t))) {
            const auto range = t->find_peers(p.addr);
            for (auto it = range.first; it != range.second; ++it) {
                if (*it != p.peer || (*it)->connection || (*it)->failcount > 0 || (*it)->last_connected == 0)
                    continue;
                (*it)->last_connected = 0;
                m_r->closedWhileFinished.woken(p.peer, p.addr, now);
                ++woken;
            }
        }
        if (woken > 0)
            qCInfo(lcBt) << "torrent downloads again: sources whose connection ended while it was finished may be dialled at once:" << woken;
    }

    std::weak_ptr<lt::aux::torrent> m_t;
    std::shared_ptr<NamesWait> m_w;
    std::shared_ptr<NamesRenewals> m_r = std::make_shared<NamesRenewals>();
};

class NamesWaitPlugin final : public lt::plugin {
public:
    explicit NamesWaitPlugin(std::shared_ptr<NamesWait> w) : m_w(std::move(w)) {}
    std::shared_ptr<lt::torrent_plugin> new_torrent(lt::torrent_handle const &h, lt::client_data_t) override
    {
        return std::make_shared<NamesWaitTorrent>(h.native_handle(), m_w);
    }

private:
    std::shared_ptr<NamesWait> m_w;
};

lt::sha1_hash truncatedV2(const lt::sha256_hash &h) { return lt::sha1_hash(h.data()); }

} // namespace

std::shared_ptr<lt::plugin> makePacingPlugin(std::shared_ptr<PacingState> state)
{
    return std::make_shared<PacingPlugin>(std::move(state));
}

void NamesWait::add(const lt::info_hash_t &ih)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (ih.has_v1()) m_ids.insert(ih.v1);
    if (ih.has_v2()) m_ids.insert(truncatedV2(ih.v2));
}

void NamesWait::remove(const lt::info_hash_t &ih)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (ih.has_v1()) m_ids.erase(ih.v1);
    if (ih.has_v2()) m_ids.erase(truncatedV2(ih.v2));
}

bool NamesWait::has(const lt::info_hash_t &ih) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return (ih.has_v1() && m_ids.count(ih.v1)) || (ih.has_v2() && m_ids.count(truncatedV2(ih.v2)));
}

void ClosedSources::closed(const void *peer, const lt::address &addr, Clock::time_point now, std::chrono::seconds reconnect)
{
    const auto same = [&](const Source &s) { return s.peer == peer && s.addr == addr; };
    const auto stale = [&](const Source &s) { return now - s.at > reconnect; };
    m_closed.erase(std::remove_if(m_closed.begin(), m_closed.end(), [&](const Source &s) { return same(s) || stale(s); }), m_closed.end());
    if (m_closed.size() >= kKept) m_closed.erase(m_closed.begin(), m_closed.begin() + std::ptrdiff_t(m_closed.size() - kKept + 1));
    m_closed.push_back({peer, addr, now});
}

std::vector<ClosedSources::Source> ClosedSources::take(Clock::time_point now, std::chrono::seconds reconnect)
{
    m_woken.erase(std::remove_if(m_woken.begin(), m_woken.end(), [&](const Source &w) { return now - w.at >= kWakeAgain; }), m_woken.end());
    std::vector<Source> out;
    for (const Source &s : m_closed) {
        if (now - s.at > reconnect) continue;   // libtorrent dials it anyway
        if (std::any_of(m_woken.begin(), m_woken.end(), [&](const Source &w) { return w.peer == s.peer && w.addr == s.addr; })) continue;
        out.push_back(s);
    }
    m_closed.clear();
    return out;
}

void ClosedSources::woken(const void *peer, const lt::address &addr, Clock::time_point now)
{
    m_woken.erase(std::remove_if(m_woken.begin(), m_woken.end(), [&](const Source &w) { return w.peer == peer && w.addr == addr; }), m_woken.end());
    m_woken.push_back({peer, addr, now});
}

std::shared_ptr<lt::plugin> makeNamesWaitPlugin(std::shared_ptr<NamesWait> wait)
{
    return std::make_shared<NamesWaitPlugin>(std::move(wait));
}

} // namespace bt
} // namespace mx
