// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The DHT for the tab "BitTorrent" of the Networks page (mx/maps/bittorrent_map.h): what libtorrent's answers
// (dht_stats_alert, dht_live_nodes_alert) become. Private to mxnet_bt; no libtorrent types, so a test makes the state.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QString>

#include <functional>

#include "mx/maps/bittorrent_map.h"
#include "mx/network_map.h"

namespace mx {
namespace bt {

// one DHT node of this session with its routing table
struct DhtTable {
    struct Live {
        QByteArray id;               // 20 bytes
        QString address;             // endpointString()
    };
    struct Lookup {
        QByteArray target;           // 20 bytes
        QByteArray type;             // libtorrent's name of it ("get_peers", "bootstrap" ...)
        int waiting = 0, answers = 0, timeouts = 0, left = 0;
    };
    QByteArray ownId;
    QString local;                   // the address it listens on, endpointString()
    bool ipv6 = false;
    QList<int> inUse, spare;         // per bucket
    QList<Lookup> lookups;
    QList<Live> live;
    bool answered = false;           // `live` has come
};

// when the map saw a node or a lookup first (ms since 1970); what is gone is forgotten
// [maps-618] when the map saw each node and lookup first; only what the last map had (at most the nodes of the
// routing tables and the lookups that run), and nothing while nobody watches (Worker::setMapWatched)
struct MapMemory {
    QHash<QByteArray, qint64> nodes;
    QHash<QString, qint64> lookups;
};

// nameOf: the name of our torrent with this info hash (20 bytes), else empty; asked only for the lookups the map keeps
// (at most kMapOwnRuns)
NetworkMap dhtMap(QList<DhtTable> tables, MapMemory &memory, const std::function<QString(const QByteArray &)> &nameOf,
                  qint64 storedTorrents, qint64 now);

// [maps-618] the counters of the map (mx/maps/bittorrent_map.h) and libtorrent's names of them (session_stats_metrics())
struct DhtMetric {
    btmap::Counter counter;
    const char *lt;
    bool level;                      // a level (nodes now), else a count that grows
};
const QList<DhtMetric> &dhtMetrics();

} // namespace bt
} // namespace mx
