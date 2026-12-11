// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k with the real core: its settings, and the download engine fetching a file it knows only by its
// BLAKE3 root. Everything runs on this computer, in a named test network, with generated data.
#include <QtNetwork/QUdpSocket>
#include <QtTest/QtTest>

#include "ed3k_fake_up.h"
#include "ed3k_plugin_impl.h"
#include "engine_env.h"
#include "mxhash/blake3.h"
#include "mxhash/links.h"
#include "core/download_request.h"
#include "core/network_manager.h"

using namespace mx;
using namespace mx::ed3k;
using namespace mx::etest;

static const QString kNet = QStringLiteral("octomx test");
// the files of a start are published at once here (no spread over 4 h, 10.4)
[[maybe_unused]] static const bool kNoStartSpread = (Publisher::s_startSpread = 0, true);

static quint16 freePort()
{
    QUdpSocket s;
    return s.bind(QHostAddress::LocalHost, 0) ? s.localPort() : 0;
}

static std::unique_ptr<Node> indexNode(Contact *c)
{
    Node::Options o;
    o.network = kNet;
    o.indexNode = true;
    o.storeNeedsContacts = 1;
    auto n = std::make_unique<Node>(Identity::generate(), o);
    auto *s = new QUdpSocket;
    if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
    n->start(s);
    *c = {n->id(), n->adopted()};
    return n;
}

class MemoryLibrary : public LibraryAccess {
public:
    QByteArray data;
    QList<SharedFile> sharedFiles() const override { return {}; }
    bool findByHash(const FileHashes &, SharedFile *) const override { return false; }
    QByteArray read(const FileHashes &, qint64 off, qint64 len) override { return data.mid(off, len); }
    QList<QByteArray> ed2kPartHashes(const FileHashes &) const override { return {}; }
};

class TstEd3kCore : public QObject {
    Q_OBJECT
private slots:
    void everySettingHasItsEffect()
    {
        SimpleSettings settings;
        QVERIFY(!settings.b(keys::ed3k::Enabled));                      // experimental: off until the user turns it on
        const quint16 port = freePort(), port2 = freePort();
        settings.setValue(keys::ed3k::Port, int(port));
        auto *p = new Ed3kPlugin(nullptr, kNet);
        QTemporaryDir dir;
        NetworkManager net(&settings, {p});
        net.initPlugins(dir.path(), nullptr, nullptr);
        net.startNetworks(true);
        QTest::qWait(200);
        QVERIFY(!net.isRunning(Net::Ed3k) && p->status().listenPort == 0);
        // ed3k/enabled
        settings.setValue(keys::ed3k::Enabled, true);
        QTRY_VERIFY_WITH_TIMEOUT(net.isRunning(Net::Ed3k), 5000);
        // ed3k/port
        QTRY_COMPARE_WITH_TIMEOUT(p->status().listenPort, int(port), 5000);
        settings.setValue(keys::ed3k::Port, int(port2));
        QTRY_COMPARE_WITH_TIMEOUT(p->status().listenPort, int(port2), 5000);
        // ed3k/nodes
        Contact c;
        auto index = indexNode(&c);
        QCOMPARE(p->status().state, ConnState::Connecting);
        settings.setValue(keys::ed3k::Nodes, QStringList{nodeLink(c)});
        QTRY_COMPARE_WITH_TIMEOUT(p->status().state, ConnState::Connected, 10000);
        QCOMPARE(p->servers().size(), 1);
        // ed3k/indexNode: others find an index here
        const auto capsSeen = [&] {
            QuicConn *q = index->connectionTo(p->node()->id());
            const Node::Session *s = q ? index->session(q) : nullptr;
            return s ? s->hello.caps : quint64(99);
        };
        // ed3k/router: on by default; in the test network a local address counts as reachable from outside
        QVERIFY(settings.b(keys::ed3k::Router));
        QTRY_COMPARE_WITH_TIMEOUT(capsSeen(), quint64(CapRouter | CapRelay), 10000);
        // ed3k/declineKinds (hidden, operator setting): none by default, the kinds named are declined whole
        QVERIFY(p->node()->options().declineKinds.isEmpty());
        settings.setValue(keys::ed3k::DeclineKinds, QStringList{"13", " 4", "99", "x"});
        QTRY_COMPARE_WITH_TIMEOUT(p->node() ? p->node()->options().declineKinds : QSet<int>(), QSet<int>({4, 13}), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(capsSeen(), quint64(CapRouter | CapRelay), 10000);
        settings.setValue(keys::ed3k::Router, false);
        QTRY_COMPARE_WITH_TIMEOUT(capsSeen(), quint64(0), 20000);
        settings.setValue(keys::ed3k::IndexNode, true);
        QTRY_COMPARE_WITH_TIMEOUT(capsSeen(), quint64(CapIndex | CapRelay), 20000);
        settings.setValue(keys::ed3k::Enabled, false);
        QTRY_VERIFY_WITH_TIMEOUT(!net.isRunning(Net::Ed3k) && p->status().listenPort == 0, 5000);
    }

    void engineDownloadsByRoot()
    {
        Contact c;
        auto index = indexNode(&c);
        MemoryLibrary lib;
        lib.data = mx::ed3k::randomBytes(7 * 1000 * 1000);
        QTemporaryDir dirA, dirB;
        const auto plugin = [](QTemporaryDir &dir, LibraryAccess *l) {
            auto p = std::make_unique<Ed3kPlugin>(nullptr, kNet);
            PluginContext x;
            x.library = l;
            x.profileDir = dir.path();
            x.dataDir = dir.filePath("ed3k");
            p->init(x);
            p->start();
            return p;
        };
        auto sharer = plugin(dirA, &lib);
        SharedFile f;
        f.name = "Big Buck Bunny.mkv";
        f.size = lib.data.size();
        f.hashed = true;
        f.hashes = hashesOf(lib.data, 3);
        sharer->setSharedFiles({f});
        sharer->addServer(nodeLink(c), {});
        QTRY_COMPARE_WITH_TIMEOUT(index->kad()->records()->sources(), 1, 20000);

        auto mine = plugin(dirB, nullptr);                              // the engine goes first
        Env env(QStringLiteral("ed3k-root"));
        env.settings.setValue(keys::ed3k::Enabled, true);
        QSignalSpy found(mine.get(), &NetworkPlugin::sourcesFound);
        mine->addServer(nodeLink(c), {});
        QTRY_COMPARE_WITH_TIMEOUT(mine->status().state, ConnState::Connected, 10000);
        EngineContext ctx;
        ctx.settings = &env.settings;
        ctx.db = env.db.get();
        ctx.uploads = env.uploads.get();
        ctx.plugins << mine.get();
        ctx.profileDir = env.root;
        env.engine = std::make_unique<DownloadEngine>(ctx);
        env.engine->setTuning(env.tuning);
        env.engine->start();
        FileHashes root;
        root.blake3 = mx::hash::Blake3::hash(lib.data);
        DownloadRequest r;                                             // started from the file's ed3k:file link
        r.uri = mx::hash::formatEd3kLink(f.name, f.size, root);
        QString err;
        QVERIFY2(resolveDownloadRequest(r, &err), qPrintable(err));
        QCOMPARE(r.size, f.size);
        QCOMPARE(r.name, f.name);
        SearchSource hit;                                              // as a search result names it: no address
        hit.net = Net::Ed3k;
        hit.uri = r.uri;
        r.sources << hit;
        const QString id = env.engine->download(r);
        QVERIFY2(env.waitDone(id, 20000), qPrintable(env.info(id).statusText + QString(" found %1").arg(found.size())));
        QVERIFY(readFile(env.info(id).savePath) == lib.data);
        QCOMPARE(env.info(id).hashes.blake3, r.hashes.blake3);
        QCOMPARE(env.info(id).hashes.ed2k, f.hashes.ed2k);             // checked over the whole file by now
        env.engineDown(true);
    }

    // review of 446d319, 1: an uploader offers a slot for a source the engine closed after a failure and holds
    // back (its retry minutes away). The real engine opens that source again some seconds after it is told of
    // it once more (Download::addSources), so the offer waits for it and is taken; never NOT_FOUND, which
    // would cost the place in the uploader's queue
    void slotOfferForAFailedSource()
    {
        Contact c;
        auto index = indexNode(&c);
        mx::ed3k::test::FakeUp up(mx::ed3k::randomBytes(2 * int(kBlock)), kNet);
        int asked = 0;
        up.first = [&](Exchange *x, const FileRequestMsg &) {
            if (++asked == 1) return x->error(Err::Denied);        // the first time: refused, the source fails
            up.grant(x, true);
        };
        QTemporaryDir dir;
        auto mine = std::make_unique<Ed3kPlugin>(nullptr, kNet);
        PluginContext x;
        x.profileDir = dir.path();
        x.dataDir = dir.filePath("ed3k");
        mine->init(x);
        mine->start();
        mine->addServer(nodeLink(c), {});
        QTRY_COMPARE_WITH_TIMEOUT(mine->status().state, ConnState::Connected, 10000);
        Env env(QStringLiteral("ed3k-offer"));
        env.settings.setValue(keys::ed3k::Enabled, true);
        env.tuning.sourceRetryBaseMs = 120000;                         // a failed source waits minutes
        EngineContext ctx;
        ctx.settings = &env.settings;
        ctx.db = env.db.get();
        ctx.uploads = env.uploads.get();
        ctx.plugins << mine.get();
        ctx.profileDir = env.root;
        env.engine = std::make_unique<DownloadEngine>(ctx);
        env.engine->setTuning(env.tuning);
        env.engine->start();
        FileHashes root;
        root.blake3 = up.root;
        DownloadRequest r;
        r.uri = mx::hash::formatEd3kLink(QStringLiteral("debian-test.iso"), up.content.size(), root);
        QString err;
        QVERIFY2(resolveDownloadRequest(r, &err), qPrintable(err));
        const QString id = env.engine->download(r);
        SearchSource s = up.source();                                  // as the plugin names a source it found
        s.user.net = Net::Ed3k;
        s.user.id = QString::fromLatin1(up.n->id().toHex());
        s.user.name = s.user.id.left(12);
        s.user.address = up.n->adopted().toString();
        s.connection = QStringLiteral("ed3k");
        emit mine->sourcesFound(id, {s});
        QTRY_VERIFY2_WITH_TIMEOUT(asked == 1, qPrintable(env.info(id).statusText), 15000);
        QTest::qWait(1500);                                            // the engine has closed the source
        QVERIFY(up.conn && up.conn->isReady());
        QVERIFY(up.offer());
        QTRY_VERIFY_WITH_TIMEOUT(up.requests.size() >= 2 || !up.errors.isEmpty(), 25000);
        QVERIFY2(up.errors.isEmpty(), "the offer was refused");
        QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
        QCOMPARE(readFile(env.info(id).savePath), up.content);
        env.engineDown(true);
    }

    // review of 0862668, the authors' answer 3: a link with a wrong size. The sources have the file at another
    // size; when two or more agree on it and nothing else serves the link's size, the download starts again once
    // with that size and gets the file (every block checked against the root under it). Hostile sources that
    // claim a false size get the one start and nothing more: their bytes never match the root, and no second
    // start follows, whatever sizes come after
    void linkWithAnotherSize_data()
    {
        QTest::addColumn<bool>("honest");
        QTest::addColumn<int>("sources");
        QTest::newRow("the sources are right") << true << 2;
        QTest::newRow("one source only") << true << 1;
        QTest::newRow("a hostile majority") << false << 2;
    }
    void linkWithAnotherSize()
    {
        QFETCH(bool, honest);
        QFETCH(int, sources);
        Contact c;
        auto index = indexNode(&c);
        const QByteArray data = mx::ed3k::randomBytes(2 * int(kBlock) + 4321);
        const QByteArray other = mx::ed3k::randomBytes(3 * int(kBlock) + 17);     // what the hostile ones send
        const QByteArray &served = honest ? data : other;
        mx::ed3k::test::FakeUp u1(served, kNet), u2(served, kNet), u3(data, kNet), u4(data, kNet);
        QTemporaryDir dir;
        auto mine = std::make_unique<Ed3kPlugin>(nullptr, kNet);
        PluginContext x;
        x.profileDir = dir.path();
        x.dataDir = dir.filePath("ed3k");
        mine->init(x);
        mine->start();
        mine->addServer(nodeLink(c), {});
        QTRY_COMPARE_WITH_TIMEOUT(mine->status().state, ConnState::Connected, 10000);
        Env env(QStringLiteral("ed3k-size"));
        env.settings.setValue(keys::ed3k::Enabled, true);
        EngineContext ctx;
        ctx.settings = &env.settings;
        ctx.db = env.db.get();
        ctx.uploads = env.uploads.get();
        ctx.plugins << mine.get();
        ctx.profileDir = env.root;
        env.engine = std::make_unique<DownloadEngine>(ctx);
        env.engine->setTuning(env.tuning);
        env.engine->start();
        QSignalSpy notices(env.engine.get(), &DownloadEngine::downloadNotice);
        FileHashes root;
        root.blake3 = mx::hash::Blake3::hash(data);
        const qint64 linkSize = honest ? data.size() + 1000 : data.size();     // honest sources: the link is wrong
        DownloadRequest r;
        r.uri = mx::hash::formatEd3kLink(QStringLiteral("debian-test.iso"), linkSize, root);
        QString err;
        QVERIFY2(resolveDownloadRequest(r, &err), qPrintable(err));
        const QString id = env.engine->download(r);
        const auto named = [&](mx::ed3k::test::FakeUp &up) {
            SearchSource s = up.source();
            s.user.net = Net::Ed3k;
            s.user.id = QString::fromLatin1(up.n->id().toHex());
            s.user.name = s.user.id.left(12);
            s.user.address = up.n->adopted().toString();
            s.connection = QStringLiteral("ed3k");
            return s;
        };
        if (sources == 1) {                                             // one source alone starts nothing again
            emit mine->sourcesFound(id, {named(u1)});
            QTRY_VERIFY_WITH_TIMEOUT(!u1.requests.isEmpty(), 20000);
            QTest::qWait(3000);
            QVERIFY(notices.isEmpty());
            QCOMPARE(env.info(id).size, linkSize);
            env.engineDown(true);
            return;
        }
        emit mine->sourcesFound(id, {named(u1), named(u2)});
        QTRY_VERIFY_WITH_TIMEOUT(!notices.isEmpty(), 20000);
        const QString text = notices.first().at(1).toString();
        QVERIFY2(text.contains(QString("The link says %1 bytes, the sources have %2 (2 of 2").arg(linkSize).arg(served.size())), qPrintable(text));
        QTRY_COMPARE_WITH_TIMEOUT(env.info(id).size, qint64(served.size()), 5000);
        QCOMPARE(env.info(id).hashes.blake3, root.blake3);
        if (honest) {
            QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
            QCOMPARE(readFile(env.info(id).savePath), data);
        } else {
            QVERIFY(!env.waitDone(id, 8000));                           // nothing of theirs matches the root
            QCOMPARE(env.info(id).done, qint64(0));
            emit mine->sourcesFound(id, {named(u3), named(u4)});        // the link's size again: no second start
            QTest::qWait(5000);
            QCOMPARE(notices.size(), 1);
            QCOMPARE(env.info(id).size, qint64(other.size()));
        }
        env.engineDown(true);
    }

    void engineRefusesAnotherFile()
    {
        // bytes from anywhere that do not make the file of this root are never a finished download
        Env env(QStringLiteral("ed3k-wrong"));
        env.settings.setValue(keys::ed3k::Enabled, true);
        auto *p = env.addPlugin(Net::Ed3k, NetworkPlugin::CanFetchRanges);
        const QByteArray data = etest::randomBytes(2 * 1000 * 1000, 5);
        SourceConfig sc;
        sc.data = etest::randomBytes(2 * 1000 * 1000, 6);
        const SearchSource s = p->addSource(QStringLiteral("ed3k:x"), sc, QStringLiteral("192.0.2.9:4680"));
        env.engineUp();
        DownloadRequest r;
        r.name = "x.bin";
        r.size = data.size();
        r.hashes.blake3 = mx::hash::Blake3::hash(data);
        r.sources << s;
        const QString id = env.engine->download(r);
        QVERIFY(!env.waitDone(id, 8000));
        QVERIFY(env.info(id).hashes.blake3 == r.hashes.blake3);
        sc.data = data;
        const SearchSource good = p->addSource(QStringLiteral("ed3k:y"), sc, QStringLiteral("192.0.2.10:4680"));
        emit p->sourcesFound(id, {good});
        QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
        QCOMPARE(readFile(env.info(id).savePath), data);
    }
};

QTEST_GUILESS_MAIN(TstEd3kCore)
#include "tst_ed3k_core.moc"
