// SPDX-License-Identifier: GPL-3.0-or-later
// [limit-616] BitTorrent: a seeder with the core's limiter (its torrents seeded from files of this computer), each
// downloader a session of its own that knows only the seeder
#include "uplimit_fixture.h"

#include "bt_test_util.h"
#include "bt_plugin_impl.h"   // [limit-617] r3 peerBytesForTests()
#include "bt_worker.h"
#include "core/rate_limiter.h"

#include <QtCore/QElapsedTimer>

#include <vector>

using namespace bttest;

namespace uplimit {
namespace {

using PeerBytes = mx::bt::Worker::PeerBytes;

mx::bt::BtPlugin *btPlugin(const Node &n) { return static_cast<mx::bt::BtPlugin *>(n.plugin.get()); }

// [limit-617] r3 the seeder's libtorrent counters of the peers of each torrent, asked at most every 50 ms (one ask for
// all downloaders of a measuring step)
struct SeederPeers {
    Node *seeder = nullptr;
    QHash<QString, std::pair<QElapsedTimer, QList<PeerBytes>>> last;
    const QList<PeerBytes> &of(const QString &id)
    {
        auto &e = last[id];
        if (!e.first.isValid() || e.first.elapsed() >= 50) {
            e.second = btPlugin(*seeder)->peerBytesForTests(id);
            e.first.start();
        }
        return e.second;
    }
};

class Leecher : public Down {
public:
    std::unique_ptr<mx::CoreRateLimiter> slow;   // [limit-616] r2b a slow downloader: its own download limit
    std::unique_ptr<Node> n;
    QString id, seeder;
    SeederPeers *peers = nullptr;
    qint64 got() override   // what came from the seeder (not from the other downloaders), as its last report says (once a second)
    {
        qint64 k = 0;
        for (const mx::TransferSource &s : n->snap(id).sources) k += s.user.address == seeder ? s.bytes : 0;
        if (g_heldUntil.isValid() && g_heldUntil.elapsed() < g_heldMs) {   // [limit-617] r4 btHoldReports(): its reports late
            if (frozen < 0) frozen = k;
            return frozen;
        }
        frozen = -1;
        return k;
    }
    // [limit-617] r3 what the SEEDER sent it, from the seeder's libtorrent now: a downloader's reports came 2 s late
    // and more on a loaded machine (its session's stats once a second, posted to the main thread), and the judge had
    // to tell a late report from a real gap. The seeder's connection to it is the one whose remote end is this
    // downloader's local end toward the seeder; a connection made again starts its counter at 0 (what the old one
    // sent is kept)
    qint64 sent()
    {
        // this downloader's connections, seen from its end: [limit-617] r4 asked at every step (a link kept from before
        // could match another connection that reuses its ports). A moment where either side lists none (a reconnect,
        // a list that failed) says nothing: the last sum (taken as closed, its counter would be counted twice)
        const QList<PeerBytes> &seen = peers->of(id);
        QSet<QString> fresh;
        for (const PeerBytes &p : btPlugin(*n)->peerBytesForTests(id)) fresh.insert(p.local + QLatin1Char(' ') + p.remote);
        if (fresh.isEmpty() || seen.isEmpty()) {
            qint64 s = base;
            for (const qint64 v : std::as_const(lastSent)) s += v;
            return s;
        }
        links = fresh;
        QHash<QString, qint64> now;
        for (const PeerBytes &p : seen)
            if (links.contains(p.remote + QLatin1Char(' ') + p.local)) now.insert(p.remote + QLatin1Char(' ') + p.local, p.sent);
        for (auto it = lastSent.cbegin(); it != lastSent.cend(); ++it)
            if (!now.contains(it.key())) base += it.value();
        lastSent = now;
        qint64 s = base;
        for (const qint64 v : std::as_const(now)) s += v;
        return s;
    }

    static inline QElapsedTimer g_heldUntil;   // [limit-617] r4 btHoldReports()
    static inline qint64 g_heldMs = 0;

private:
    QSet<QString> links;
    QHash<QString, qint64> lastSent;
    qint64 base = 0;
    qint64 frozen = -1;
};

class BtSide : public Side {
public:
    explicit BtSide(int torrents) : m_torrents(torrents) {}
    ~BtSide() override
    {
        downs.clear();
        seeder.reset();
    }
    const char *name() const override { return "BitTorrent"; }
    mx::Settings *settings() override { return &seeder->settings; }
    bool start(mx::RateLimiter *lim, const QString &d, int) override
    {
        dir = d;
        seeder = std::make_unique<Node>(dir + QStringLiteral("/seed"), /*limitLan*/ true);
        seeder->limiter = lim;
        seeder->create();
        peers.seeder = seeder.get();   // [limit-617] r3
        if (!seeder->start()) return false;
        for (int i = 0; i < m_torrents; ++i) {
            const QString src = dir + QStringLiteral("/share/octomx-limit-%1.bin").arg(i);
            makeFile(src, 48 * 1024 * 1024, 7 + i);
            QString err;
            if (!seeder->be->seedLocalFile(src, &err)) return false;
            if (!QTest::qWaitFor([&] { return seeder->seeded.contains(src); }, 60000)) return false;
            ids << seeder->seeded.value(src);
            if (!QTest::qWaitFor([&] { return seeder->snap(ids.last()).state == mx::TransferState::Seeding; }, 20000)) return false;
        }
        return true;
    }
    Down *add(const DownOpts &o) override
    {
        if (o.exempt || o.torrent >= ids.size()) return nullptr;   // not here
        auto l = std::make_unique<Leecher>();
        l->id = ids[o.torrent];
        l->peers = &peers;   // [limit-617] r3
        l->seeder = seeder->endpoint();
        l->n = std::make_unique<Node>(dir + QStringLiteral("/leech%1").arg(downs.size()), /*limitLan*/ true);
        if (o.slowBps > 0) {   // [limit-616] r2b a peer that cannot take more: libtorrent's download limit of its session
            l->slow = std::make_unique<mx::CoreRateLimiter>(nullptr);
            l->slow->setLimitLan(true);
            l->slow->setLimits(int(o.slowBps), 0);
            l->n->limiter = l->slow.get();
        }
        l->n->create();
        if (!l->n->start()) return nullptr;
        QString err;
        if (l->n->be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1&dn=x").arg(l->id), {}, dir + QStringLiteral("/leech%1-dl").arg(downs.size()),
                                 false, {}, &err) != l->id)
            return nullptr;
        l->n->ctl->addPeer(l->id, seeder->endpoint());
        if (!QTest::qWaitFor([&] { return l->n->metadata.contains(l->id); }, 20000)) return nullptr;
        l->n->be->resumeTorrent(l->id);
        l->n->ctl->addPeer(l->id, seeder->endpoint());
        downs.push_back(std::move(l));
        return downs.back().get();
    }

    std::unique_ptr<Node> seeder;
    SeederPeers peers;   // [limit-617] r3
    QStringList ids;
    QString dir;
    std::vector<std::unique_ptr<Leecher>> downs;

private:
    int m_torrents;
};

} // namespace

std::unique_ptr<Side> makeBt(int torrents) { return std::make_unique<BtSide>(torrents); }
int btUploadFlows(int withRequests, int unchoked) { return mx::bt::Worker::uploadFlows(withRequests, unchoked); }
void btHoldReports(qint64 ms)   // [limit-617] r4
{
    Leecher::g_heldUntil.start();
    Leecher::g_heldMs = ms;
}
qint64 btSentTo(Down *d)   // [limit-617] r3
{
    auto *l = dynamic_cast<Leecher *>(d);
    return l ? l->sent() : -1;
}

} // namespace uplimit
