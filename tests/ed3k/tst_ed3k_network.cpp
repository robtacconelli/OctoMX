// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k end to end on this computer: an index node, a user who shares and one who downloads, in a named
// test network that cannot reach the public one. Only generated data.
#include <QtNetwork/QUdpSocket>
#include <QtTest/QtTest>

#include "ed3k_plugin_impl.h"
#include "mxhash/blake3.h"

using namespace mx;
using namespace mx::ed3k;

static const QString kNet = QStringLiteral("octomx test");

class FakeLibrary : public LibraryAccess {
public:
    QHash<QByteArray, QByteArray> data;                    // sha1 -> content
    std::atomic_bool damaged{false};
    SharedFile add(const QString &name, const QByteArray &d)
    {
        SharedFile f;
        f.name = name;
        f.path = "/nowhere/" + name;
        f.size = d.size();
        f.hashed = true;
        f.hashes.sha1 = QCryptographicHash::hash(d, QCryptographicHash::Sha1);
        f.hashes.ed2k = QCryptographicHash::hash(d, QCryptographicHash::Md4);
        data.insert(f.hashes.sha1, d);
        return f;
    }
    QList<SharedFile> sharedFiles() const override { return {}; }
    bool findByHash(const FileHashes &, SharedFile *) const override { return false; }
    QByteArray read(const FileHashes &h, qint64 off, qint64 len) override
    {
        QByteArray d = data.value(h.sha1).mid(off, len);
        if (damaged && off == 2 * kBlock && d.size() > 9) d[9] = char(d[9] ^ 1);
        return d;
    }
    QList<QByteArray> ed2kPartHashes(const FileHashes &) const override { return {}; }
};

struct User {
    QTemporaryDir dir;
    FakeLibrary lib;
    std::unique_ptr<Ed3kPlugin> p;
    User() { make(); }
    void make()
    {
        p = std::make_unique<Ed3kPlugin>(nullptr, kNet);
        PluginContext c;
        c.library = &lib;
        c.profileDir = dir.path();
        c.dataDir = dir.filePath("ed3k");
        c.clientName = "OctoMX";
        c.clientVersion = "test";
        p->init(c);
    }
    ~User() { p.reset(); }
};

struct IndexNode {
    std::unique_ptr<Node> n;
    Contact contact;
    IndexNode()
    {
        Node::Options o;
        o.network = kNet;
        o.agent = "index";
        o.indexNode = true;
        o.storeNeedsContacts = 1;
        n = std::make_unique<Node>(Identity::generate(), o);
        auto *s = new QUdpSocket;
        if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
        n->start(s);
        contact = {n->id(), n->adopted()};
    }
};

// fetches a file from one source the way the engine does
struct Fetch {
    std::unique_ptr<RangeSource> s;
    QByteArray got;
    qint64 size, next = 0, step, done = 0;
    QString error;
    Fetch(RangeSource *src, qint64 n, qint64 stepBytes) : s(src), got(n, 0), size(n), step(stepBytes)
    {
        QObject::connect(src, &RangeSource::stateChanged, src, [this] { more(); });
        QObject::connect(src, &RangeSource::data, src, [this](qint64 off, const QByteArray &b) { got.replace(off, b.size(), b); });
        QObject::connect(src, &RangeSource::requestFinished, src, [this](qint64, qint64 len, bool ok, const QString &e) {
            if (ok) done += len;
            else error = e;
            more();
        });
        src->open();
    }
    int open = 0;
    void more()
    {
        while (next < size && error.isEmpty() && (s->state() == RangeSource::Ready || s->state() == RangeSource::Busy)
               && (next - done) < s->maxPendingRequests() * step) {
            const qint64 n = qMin(step, size - next), at = next;
            next += n;
            s->request(at, n);
        }
    }
};

class TstEd3kNetwork : public QObject {
    Q_OBJECT
    static SearchSource sourceOf(const User &u)
    {
        PeerAddr a;
        a.id = u.p->node()->id();
        a.ep = u.p->node()->adopted();
        SearchSource s;
        s.net = Net::Ed3k;
        s.uri = peerUri(a);
        return s;
    }
private slots:
    void publishSearchDownload()
    {
        IndexNode index;
        User a, b;
        const QByteArray content = randomBytes(5 * int(kBlock) + 12345);
        const SharedFile big = a.lib.add("Big.Buck.Bunny.test.mkv", content);
        const SharedFile note = a.lib.add("Big Buck Bunny notes.txt", "a small file");
        a.p->setSharedFiles({big, note});
        a.p->start();
        b.p->start();
        a.p->addServer(nodeLink(index.contact), {});
        b.p->addServer(nodeLink(index.contact), {});
        QTRY_COMPARE_WITH_TIMEOUT(index.n->kad()->records()->files(), 2, 30000);
        QTRY_COMPARE_WITH_TIMEOUT(index.n->kad()->records()->sources(), 2, 30000);
        const auto under = [&](const char *word) {         // keywords go out one by one
            KadAnswerMsg x;
            index.n->kad()->records()->findFiles(keywordTarget(word), {}, &x, QDateTime::currentSecsSinceEpoch());
            return int(x.files.size());
        };
        QTRY_COMPARE_WITH_TIMEOUT(under("bunny"), 2, 30000);
        QTRY_COMPARE_WITH_TIMEOUT(b.p->status().state, ConnState::Connected, 10000);

        QSignalSpy hits(b.p.get(), &NetworkPlugin::searchHits), done(b.p.get(), &NetworkPlugin::searchDone);
        SearchQuery q;
        q.id = 7;
        q.text = "bunny BIG buck";
        q.type = MediaType::Video;
        b.p->search(q);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 10000);
        QCOMPARE(hits.size(), 1);
        const auto l = hits[0][1].value<QList<SearchHit>>();
        QCOMPARE(l.size(), 1);                             // the text file is not a video
        const SearchHit h = l[0];
        QCOMPARE(h.fileName, big.name);
        QCOMPARE(h.size, big.size);
        QCOMPARE(h.hashes.blake3, mx::hash::Blake3::hash(content));
        QVERIFY(h.hashes.ed2k.isEmpty());                  // only a claim

        QSignalSpy found(b.p.get(), &NetworkPlugin::sourcesFound), more(b.p.get(), &NetworkPlugin::hashesLearned);
        b.p->findSources("d1", h.hashes, h.size, h.fileName);
        QTRY_COMPARE_WITH_TIMEOUT(found.size(), 1, 10000);
        const auto src = found[0][1].value<QList<SearchSource>>();
        QCOMPARE(src.size(), 1);
        QSignalSpy ups(a.p.get(), &NetworkPlugin::uploadChanged);
        Fetch f(b.p->openSource("d1", h.hashes, h.size, src[0]), h.size, 100000);      // requests that fit no block
        QTRY_VERIFY2_WITH_TIMEOUT(f.done == h.size || !f.error.isEmpty(), qPrintable(f.s->stateText()), 20000);
        QCOMPARE(f.error, QString());
        QVERIFY(f.got == content);
        QCOMPARE(more.size(), 1);
        QCOMPARE(more[0][1].value<FileHashes>().ed2k, big.hashes.ed2k);
        QVERIFY(!ups.isEmpty());
        // a file of one block needs no hash exchange
        FileHashes small;
        small.blake3 = mx::hash::Blake3::hash("a small file");
        QVERIFY(!b.p->openSource("d2", FileHashes(), 12, src[0]));
        std::unique_ptr<RangeSource> none(b.p->openSource("d2", small, 12, sourceOf(a)));
        none.reset();
        Fetch g(b.p->openSource("d2", small, 12, sourceOf(a)), 12, 256 * 1024);
        QTRY_VERIFY_WITH_TIMEOUT(g.done == 12 || !g.error.isEmpty(), 10000);
        QCOMPARE(g.got, QByteArray("a small file"));
        // the network is switched off while the engine still holds a source
        b.p->stop();
        QTRY_VERIFY_WITH_TIMEOUT(g.s->state() == RangeSource::Failed || g.s->state() == RangeSource::Closed, 5000);
        g.s->open();
        QTest::qWait(20);
        QCOMPARE(g.s->state(), RangeSource::Failed);
    }
    void wrongDataIsNeverDelivered()
    {
        User a, b;
        const QByteArray content = randomBytes(4 * int(kBlock));
        a.p->setSharedFiles({a.lib.add("ubuntu-test.iso", content)});
        a.p->start();
        b.p->start();
        FileHashes h;
        h.blake3 = mx::hash::Blake3::hash(content);
        // until the uploader has made its hash tree the file is not there
        Fetch *f = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 10000);
        a.lib.damaged = true;
        f = new Fetch(b.p->openSource("d", h, content.size(), sourceOf(a)), content.size(), kBlock);
        QTRY_COMPARE_WITH_TIMEOUT(f->s->state(), RangeSource::Failed, 20000);
        QCOMPARE(f->s->stateText(), QString("Sent wrong data"));
        QCOMPARE(f->done, 2 * kBlock);
        QVERIFY(f->got.left(2 * kBlock) == content.left(2 * kBlock));
        QCOMPARE(f->got.mid(2 * kBlock), QByteArray(2 * kBlock, 0));
        // told about it, the uploader checks its copy and shares the file no more
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 5000);
        f->s->open();
        QTest::qWait(50);
        QCOMPARE(f->s->state(), RangeSource::Failed);
        QVERIFY(f->s->stateText().startsWith("Not used"));
        delete f;
        // a second bad block within a day: banned, also after a restart of the program
        QVERIFY(!b.p->node()->banned(a.p->node()->id()));
        a.p->setSharedFiles({a.lib.add("ubuntu-test.iso", content)});
        a.lib.damaged = false;
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 10000);
        a.lib.damaged = true;
        QTest::qWait(50);
        b.make();                                          // the plugin again, with its profile
        b.p->start();
        f = new Fetch(b.p->openSource("d", h, content.size(), sourceOf(a)), content.size(), kBlock);
        QTRY_VERIFY2_WITH_TIMEOUT(b.p->node()->banned(a.p->node()->id()), qPrintable(f->s->stateText()), 20000);
        delete f;
        b.make();
        b.p->start();
        QVERIFY(b.p->node()->banned(a.p->node()->id()));
        // a false size finds no use either
        User c;
        c.p->start();
        std::unique_ptr<Fetch> x(new Fetch(c.p->openSource("d", h, content.size() - 5, sourceOf(a)), 100, 100));
        QTRY_COMPARE_WITH_TIMEOUT(x->s->state(), RangeSource::Failed, 10000);
    }
    void queue()
    {
        User a;
        const QByteArray content = randomBytes(3 * int(kBlock));
        a.p->setSharedFiles({a.lib.add("debian-test.iso", content)});
        a.p->start();
        FileHashes h;
        h.blake3 = mx::hash::Blake3::hash(content);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 10000);
        std::vector<std::unique_ptr<User>> users;
        std::vector<std::unique_ptr<RangeSource>> src;
        for (int i = 0; i < 5; ++i) {
            users.push_back(std::make_unique<User>());
            users.back()->p->start();
            src.emplace_back(users.back()->p->openSource("d", h, content.size(), sourceOf(a)));
            src.back()->open();
            QTRY_VERIFY_WITH_TIMEOUT(src.back()->state() == RangeSource::Ready || src.back()->state() == RangeSource::Queued, 10000);
        }
        QCOMPARE(src[3]->state(), RangeSource::Ready);     // four slots without the shared pool
        QCOMPARE(src[4]->state(), RangeSource::Queued);
        QCOMPARE(src[4]->stateText(), QString("Remotely Queued (1)"));
        src[0]->close();
        QTRY_COMPARE_WITH_TIMEOUT(src[4]->state(), RangeSource::Ready, 5000);
        src.clear();
    }
    void holePunching()
    {
        // a leaf that says it is behind a router, reached only through the index node as its relay
        IndexNode relay;
        const auto leafNode = [&] {
            Node::Options o;
            o.network = kNet;
            o.assumeClosed = true;
            auto n = std::make_unique<Node>(Identity::generate(), o);
            auto *s = new QUdpSocket;
            if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
            n->start(s);
            n->kad()->addSeed(relay.contact, true);
            return n;
        };
        auto leaf = leafNode(), other = leafNode();
        QTRY_COMPARE_WITH_TIMEOUT(leaf->relays().size(), 1, 10000);
        PeerAddr p;
        p.id = leaf->id();
        p.relays = leaf->relays();
        QuicConn *got = nullptr;
        bool called = false;
        other->reach(p, [&](QuicConn *c) { got = c; called = true; });
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QVERIFY(got);
        QCOMPARE(got->peerId(), leaf->id());
        // nobody holds a reservation under this ID
        called = false;
        p.id = randomBytes(16);
        other->reach(p, [&](QuicConn *c) { got = c; called = true; }, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QVERIFY(!got);
    }
    void hostileRequests()
    {
        // whatever a peer sends after its Hello, the node answers or drops it and lives on
        IndexNode index;
        Node::Options o;
        o.network = kNet;
        Node n(Identity::generate(), o);
        auto *s = new QUdpSocket;
        QVERIFY(s->bind(QHostAddress::LocalHost, 0));
        n.start(s);
        PeerAddr p;
        p.id = index.contact.id;
        p.ep = index.contact.ep;
        QPointer<QuicConn> c;
        n.reach(p, [&](QuicConn *x) { c = x; });
        QTRY_VERIFY_WITH_TIMEOUT(c, 10000);
        int answers = 0, asked = 0;
        KadRequestMsg kr;
        kr.target = QByteArray(16, 't');
        kr.kind = 1;
        kr.store.emplace();
        const QList<QByteArray> seeds = {kr.encode(), QByteArray(), "\x0a\x10" + QByteArray(16, 'x'), QByteArray(3000, '\xff')};
        for (int i = 0; i < 600 && c; ++i) {
            QByteArray b = seeds[i % 4];
            if (!b.isEmpty() && i % 3) b[int(i * 7919 % b.size())] = char(i);
            ++asked;
            n.request(c, Msg(1 + i % 45), b, 5000, [&](int, const QByteArray &) { ++answers; });
            if (i % 20 == 19) QTRY_VERIFY_WITH_TIMEOUT(answers == asked, 20000);
        }
        QTRY_COMPARE_WITH_TIMEOUT(answers, asked, 20000);
        QVERIFY(c && c->isReady());
        // a record for an address or key that is not the sender's is refused
        KadRequestMsg lie;
        lie.target = QByteArray(16, 't');
        lie.kind = int(Kind::Source);
        lie.store.emplace();
        lie.store->source.emplace();
        lie.store->source->id = QByteArray(16, 'v');
        QByteArray reply;
        n.request(c, Msg::KadRequest, lie.encode(), 5000, [&](int, const QByteArray &b) { reply = b; });
        QTRY_VERIFY_WITH_TIMEOUT(!reply.isEmpty(), 5000);
        KadAnswerMsg a;
        QVERIFY(a.parse(reply));
        QCOMPARE(a.results.value(0), quint64(Rejected));
    }
    void nodeList()
    {
        IndexNode index;
        const auto id = Identity::generate();
        const auto list = [&](const QString &network, qint64 created) {
            PbWriter b, f, g;
            b.num(1, quint64(created));
            b.bytes(2, packContacts({index.contact}, false));
            b.bytes(5, H("ed3k v1 nodes net", netIdOf(network), 16));
            g.num(1, 1);
            g.bytes(2, id->sign("ed3k v1 nodes" + b.out));
            f.bytes(1, b.out);
            f.bytes(2, id->publicKey());
            f.alwaysBytes(3, g.out);
            return "ed3knod\1" + f.out;
        };
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        const QByteArray good = list(kNet, now);
        User u;                                            // imported while the network is off, used at the start
        QCOMPARE(u.p->importServers(list("another network", now)), -1);
        QCOMPARE(u.p->importServers(list(kNet, now + 7200)), -1);
        for (int i = 8; i < good.size(); ++i) {
            QByteArray bad = good;
            bad[i] = char(bad[i] ^ 4);
            QCOMPARE(u.p->importServers(bad), -1);         // signed: any change is seen
        }
        QCOMPARE(u.p->importServers(good), 1);
        u.p->start();
        QTRY_VERIFY_WITH_TIMEOUT(u.p->node()->connectionTo(index.contact.id), 10000);
    }
    void links()
    {
        const Contact c = parseNodeLink("ed3k:node?id=cf617f4479e97358c9d31741900a90ae&ep=8.8.4.4:4680");
        QCOMPARE(c.ep.toString(), QString("8.8.4.4:4680"));
        QCOMPARE(parseNodeLink(nodeLink(c)), c);
        for (const char *bad : {"", "ed3k:node?id=cf&ep=8.8.4.4:1", "ed3k:Node?id=cf617f4479e97358c9d31741900a90ae&ep=8.8.4.4:1",
                                "ed3k:node?id=cf617f4479e97358c9d31741900a90ae", "ed3k:node?id=cf617f4479e97358c9d31741900a90ae&ep=8.8.4.4:0",
                                "ed3k:node?id=cf617f4479e97358c9d31741900a90ag&ep=8.8.4.4:1"})
            QVERIFY2(parseNodeLink(bad).id.isEmpty(), bad);
        PeerAddr p;
        p.id = c.id;
        p.ep = c.ep;
        p.relays = {c};
        const PeerAddr q = parsePeerUri(peerUri(p), false);
        QCOMPARE(q.id, p.id);
        QCOMPARE(q.ep, p.ep);
        QCOMPARE(q.relays, p.relays);
    }
};

QTEST_GUILESS_MAIN(TstEd3kNetwork)
#include "tst_ed3k_network.moc"
