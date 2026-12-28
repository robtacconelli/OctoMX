// SPDX-License-Identifier: GPL-3.0-or-later
// [limit-616] the OctoMX network (overlay): one instance uploads, others download from it through the plugin's
// own download source, as the engine does
#include "uplimit_fixture.h"

#include "ovl_test_support.h"

#include <vector>

using namespace ovltest;

namespace uplimit {
namespace {

class OvlDown : public QObject, public Down {
public:
    std::unique_ptr<Instance> me;
    mx::RangeSource *src = nullptr;
    qint64 size = 0, next = 0, received = 0;
    int pending = 0;
    // [ed2kslots-617] r2 the ms after its first data from which the uploader's link to it carries (almost) nothing
    qint64 stopReadAfterMs = -1;
    QElapsedTimer since;
    QTimer phase;
    ~OvlDown() override
    {
        if (src) {
            src->close();
            delete src;
        }
    }
    qint64 got() override { return received; }
    void pump()
    {
        if (src->state() != mx::RangeSource::Ready && src->state() != mx::RangeSource::Busy) return;
        while (pending < src->maxPendingRequests()) {
            if (next >= size) next = 0;   // round and round
            const qint64 len = qMin(src->preferredRequestSize(), size - next);
            ++pending;
            const qint64 off = next;
            next += len;
            src->request(off, len);
        }
    }
};

class OvlSide : public Side {
public:
    ~OvlSide() override
    {
        downs.clear();
        up.reset();
    }
    const char *name() const override { return "OctoMX network"; }
    mx::Settings *settings() override { return &up->settings; }
    bool start(mx::RateLimiter *lim, const QString &, int nSlots) override
    {
        up = std::make_unique<Instance>(QStringLiteral("Bob"));
        mx::PluginContext ctx;
        ctx.settings = &up->settings;
        ctx.library = &up->library;
        ctx.limiter = lim;
        ctx.profileDir = up->profile;
        ctx.dataDir = up->profile + QStringLiteral("/overlay");
        ctx.screenName = QStringLiteral("Bob");
        up->plugin->init(ctx);
        up->settings.setValue(QString(mx::keys::transfers::MaxUploads), nSlots);
        mx::ovl::OverlayPlugin::TestOptions o;
        o.dht = o.mdns = o.reconnect = o.pex = false;
        o.listenPort = 0;
        up->plugin->setTestOptions(o);
        if (stallWindowMs > 0) {   // [ed2kslots-617] r2
            mx::ovl::OverlayTimings t = up->plugin->timings();
            t.uploadStallMs = stallWindowMs;
            t.uploadStallHoldMs = stallHoldMs;
            t.linkDeadMs = 600000;
            up->plugin->setTimings(t);
        }
        clock.start();
        QObject::connect(up->plugin, &mx::NetworkPlugin::logMessage, up->plugin, [this](const QString &t) {
            log.append({qint64(clock.elapsed()), t});
            if (onLog) onLog(t);
        });
        up->start();
        file = up->library.addGenerated(up->profile, QStringLiteral("big-64MB.bin"), 64LL * 1024 * 1024, 4242);
        up->setShared();
        return up->plugin->listenPort() != 0;
    }
    Down *add(const DownOpts &o) override
    {
        if (o.exempt) return nullptr;   // not here
        auto d = std::make_unique<OvlDown>();
        d->me = std::make_unique<Instance>(QStringLiteral("Dl%1").arg(downs.size()));
        mx::ovl::OverlayPlugin::TestOptions to;
        to.dht = to.mdns = to.reconnect = to.pex = false;
        to.listenPort = 0;
        d->me->plugin->setTestOptions(to);
        if (stallWindowMs > 0) {   // [ed2kslots-617] r2 a link that carries little stays (as one whose peer still talks)
            mx::ovl::OverlayTimings t = d->me->plugin->timings();
            t.linkDeadMs = 600000;
            d->me->plugin->setTimings(t);
        }
        d->me->start();
        if (!link(*up, *d->me)) return nullptr;
        // [ed2kslots-617] r2 a slow line from the uploader to it: librats' send ceiling of that link (UDP), the uploader's
        // own; "stops reading": 1 byte a second from its first data + stopReadAfterMs on
        const QString node = d->me->plugin->nodeId();
        if (o.slowBps > 0) up->plugin->node()->setSendCeilingForTests(node, o.slowBps);
        d->stopReadAfterMs = o.stopReadAfterMs;
        if (o.stopReadAfterMs >= 0) {
            OvlDown *x = d.get();
            mx::ovl::RatsNode *n = up->plugin->node();
            QObject::connect(&d->phase, &QTimer::timeout, x, [x, n, node] {
                if (!x->since.isValid() || x->since.elapsed() < x->stopReadAfterMs) return;
                n->setSendCeilingForTests(node, 1);
                x->phase.stop();
            });
            d->phase.start(20);
        }
        mx::FileHashes h;
        h.sha1 = file.hashes.sha1;
        mx::SearchSource s;
        s.net = mx::Net::Overlay;
        s.user = up->me();
        s.extra.insert(QStringLiteral("node"), up->plugin->nodeId());
        d->size = file.size;
        d->src = d->me->plugin->openSource(QStringLiteral("dl-limit-%1").arg(downs.size()), h, file.size, s);
        if (!d->src) return nullptr;
        OvlDown *x = d.get();
        QObject::connect(d->src, &mx::RangeSource::data, x, [x](qint64, const QByteArray &b) {
            if (!x->since.isValid()) x->since.start();
            x->received += b.size();
        });
        QObject::connect(d->src, &mx::RangeSource::requestFinished, x, [x](qint64, qint64, bool, const QString &) { --x->pending; x->pump(); });
        QObject::connect(d->src, &mx::RangeSource::stateChanged, x, [x] { x->pump(); });
        d->src->open();
        downs.push_back(std::move(d));
        return x;
    }

    void stallTimes(qint64 windowMs, qint64 holdMs) override
    {
        stallWindowMs = windowMs;
        stallHoldMs = holdMs;
    }
    // [ed2kslots-617] r2 the downloader re-opens after its slot was closed (its source does that by itself once the
    // close reaches it: the link to it carries its usual rate again first): 1 when its request waits in the uploader's queue
    QList<std::pair<qint64, qint64>> linkBooking() override { return up->plugin->linkBooking(); }   // [ed2kslots-617] r3
    int askAgain(Down *d) override
    {
        for (const auto &x : downs) {
            if (x.get() != d) continue;
            x->phase.stop();
            up->plugin->node()->setSendCeilingForTests(x->me->plugin->nodeId(), 0);
            const bool queued = QTest::qWaitFor([&] { return x->src->state() == mx::RangeSource::Queued; }, 15000);
            return queued ? 1 : 0;
        }
        return -1;
    }

    std::unique_ptr<Instance> up;
    mx::SharedFile file;
    std::vector<std::unique_ptr<OvlDown>> downs;
    QElapsedTimer clock;
    qint64 stallWindowMs = 0, stallHoldMs = 0;
};

} // namespace

std::unique_ptr<Side> makeOverlay() { return std::make_unique<OvlSide>(); }

} // namespace uplimit
