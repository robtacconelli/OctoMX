// SPDX-License-Identifier: GPL-3.0-or-later
// [iss-1] Ids and byte counts of the BitTorrent upload rows (Worker::refreshPeers, sweepUploads).
// A row is one upload to one peer: key "bt:<infohash>:<ip:port>". The same peer can have many rows over time
// (it stops wanting pieces, leaves, comes back). The core keeps an ended row (UploadTracker, possibly until the
// user clears it) and ignores reports for its id, so a new row never gets an id given before: every row is
// "bt:<infohash>/<n>:<ip:port>" with n from one counter (the part after the second ':' stays the endpoint,
// BtPlugin::cancelUpload reads it there).
// libtorrent goes on counting what it sent a peer that comes back, from the last count in whole KiB
// (peer_list.cpp, prev_amount_upload), and a link that stays after a row ended goes on from its count: a new
// row starts below that count. That count is kept per key for at most `cap` keys, the oldest ended first, and
// dropped when the torrent goes. Lost for a key that was dropped: the correction only, the new row then also
// counts what libtorrent restored (at most what the peer's earlier rows had). Ids stay unique either way.
#pragma once

#include <QtCore/QString>

#include <cstddef>
#include <cstdint>
#include <map>

namespace mx::bt {

class UpMemory {
public:
    explicit UpMemory(std::size_t cap = 4096) : m_cap(cap) {}

    // the id of a new row of `key`, never given before by this memory
    QString newId(const QString &key)
    {
        const int colon = key.indexOf(QLatin1Char(':'), 3);
        return key.left(colon) + QLatin1Char('/') + QString::number(++m_serial) + key.mid(colon);
    }

    // a row of `key` ended; `lastTotal` is libtorrent's count for the peer then (-1: nothing to remember)
    void ended(const QString &key, qint64 lastTotal)
    {
        forget(key);
        if (lastTotal < 0) return;
        const std::uint64_t seq = ++m_seq;
        m_byKey[key] = Entry{lastTotal, seq};
        m_order[seq] = key;
        while (m_byKey.size() > m_cap) {
            const auto oldest = m_order.begin();
            m_byKey.erase(oldest->second);
            m_order.erase(oldest);
        }
    }

    // the base of a new row of `key` whose libtorrent count is `total` now: minus what the peer's earlier rows had
    // when libtorrent goes on from it, else 0. The memory of the key is used up.
    qint64 takeBase(const QString &key, qint64 total)
    {
        const auto it = m_byKey.find(key);
        if (it == m_byKey.end()) return 0;
        const qint64 last = it->second.lastTotal;
        forget(key);
        const qint64 had = total >= last ? last : (last & ~qint64(1023));
        return total >= had ? -had : 0;
    }

    // the torrent went: its keys are dropped
    void torrentGone(const QString &infohash)
    {
        const QString prefix = QStringLiteral("bt:") + infohash + QLatin1Char(':');
        for (auto it = m_byKey.lower_bound(prefix); it != m_byKey.end() && it->first.startsWith(prefix);) {
            m_order.erase(it->second.seq);
            it = m_byKey.erase(it);
        }
    }

    std::size_t size() const { return m_byKey.size(); }
    bool remembers(const QString &key) const { return m_byKey.count(key) != 0; }

private:
    struct Entry {
        qint64 lastTotal = 0;
        std::uint64_t seq = 0;
    };
    void forget(const QString &key)
    {
        const auto it = m_byKey.find(key);
        if (it == m_byKey.end()) return;
        m_order.erase(it->second.seq);
        m_byKey.erase(it);
    }

    std::size_t m_cap;
    std::uint64_t m_serial = 0, m_seq = 0;
    std::map<QString, Entry> m_byKey;
    std::map<std::uint64_t, QString> m_order;   // ended order: the first is the oldest
};

} // namespace mx::bt
