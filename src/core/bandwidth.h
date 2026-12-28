// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX core: BandwidthService: samples the RateLimiter totals once per second, keeps one hour
// of history, session totals, and all-time totals persisted in the stats table
// ("allTimeDownloaded"/"allTimeUploaded"; written every 60 s and on shutdown).
#pragma once

#include <QtCore/QList>
#include <QtCore/QPair>
#include <QtCore/QTimer>

#include <array>
#include <functional>

#include "mx/services.h"

namespace mx {

class CoreRateLimiter;
class Database;

class CoreBandwidth : public BandwidthService {
    Q_OBJECT
public:
    CoreBandwidth(CoreRateLimiter *limiter, Database *db, QObject *parent = nullptr);

    void start();          // loads all-time totals, starts the 1 Hz timer
    void shutdown();       // persists totals
    void tickNow();        // take one sample immediately (tests)
    // [ed3kcount-617] called right after each traffic line (every 10 minutes and at the quit): the networks' own lines
    void setAfterTrafficLine(std::function<void()> f) { m_afterTrafficLine = std::move(f); }
    // [limit-617] the I2P router's own bytes (received, sent, passed on for others) since the start, for the traffic line;
    // r2 received and sent -1 when the router did not report them (an older octomx-i2p); r3 and whether a router counted
    // at all and runs now (the line says "did not run", "running" or "stopped")
    struct I2pRouterBytes {
        qint64 received = -1, sent = -1, passed = 0;
        bool ran = false, running = false;
    };
    void setI2pTraffic(std::function<I2pRouterBytes()> f) { m_i2pTraffic = std::move(f); }

    QList<BandwidthSample> history(int seconds = 600) const override;
    BandwidthSample current() const override;
    qint64 totalDownloaded() const override;
    qint64 totalUploaded() const override;
    qint64 filesDownloaded() const override;   // [ui-l]
    qint64 filesUploaded() const override;
    qint64 allTimeDownloaded() const override;
    qint64 allTimeUploaded() const override;

private:
    void persist();
    void logTraffic() const;   // [iss-73]
    CoreRateLimiter *m_limiter;
    Database *m_db;
    QTimer m_timer;
    QList<BandwidthSample> m_history;   // newest last, ≤ 3600
    qint64 m_lastDown = 0, m_lastUp = 0;
    qint64 m_lastPayDown = 0, m_lastPayUp = 0;
    QList<qint64> m_lastNet;               // per Net index: down totals then up totals
    qint64 m_baseDown = 0, m_baseUp = 0;   // all-time totals at start
    qint64 m_startDown = 0, m_startUp = 0; // limiter totals at start
    qint64 m_lastTickMs = 0;
    int m_ticks = 0;
    qint64 m_startedMs = 0;                  // [iss-73] start(): the log's traffic line counts from here
    QList<QPair<qint64, qint64>> m_startNet; // [iss-73] per Net index, down then up: (all, file data) at start()
    std::function<void()> m_afterTrafficLine;   // [ed3kcount-617]
    std::function<I2pRouterBytes()> m_i2pTraffic;   // [limit-617]
};

} // namespace mx
