// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k router mode (Protocol.md 2, 9.3, 9.4, 10.3, 10.8, 11) and what a storing node holds, on this computer in
// a named test network that cannot reach the public one. Only generated data. Addresses of other sites are from
// the benchmarking range 198.18.0.0/15, which no real host uses.
#include <QtNetwork/QUdpSocket>
#include <QtTest/QtTest>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "ed3k_test_util.h"
#include "mxhash/blake3.h"

namespace {

struct Router {
    std::unique_ptr<Node> n;
    Contact contact;
    explicit Router(int relaySlots = 16, bool closed = false)
    {
        Node::Options o;
        o.network = kNet;
        o.agent = "router";
        o.router = true;                               // in the test network a local address is open
        o.relaySlots = relaySlots;
        o.assumeClosed = closed;
        o.storeNeedsContacts = 1;
        n = std::make_unique<Node>(Identity::generate(), o);
        auto *s = new QUdpSocket;
        if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
        n->start(s);
        contact = {n->id(), n->adopted()};
    }
};

std::unique_ptr<Node> leafNode(bool closed = false, const QHostAddress &at = QHostAddress::LocalHost)
{
    Node::Options o;
    o.network = kNet;
    o.assumeClosed = closed;
    o.storeNeedsContacts = 1;
    auto n = std::make_unique<Node>(Identity::generate(), o);
    auto *s = new QUdpSocket;
    if (!s->bind(at, 0)) {
        delete s;
        return nullptr;
    }
    n->start(s);
    return n;
}

Endpoint site(int s, int host = 1) { return Endpoint::parse(QString("198.18.%1.%2:4680").arg(s).arg(host)); }

// a keyword record of `who` for a file named `name`, under the target of `word`
SignedMsg keywordRecord(const Identity &who, const QString &word, const QByteArray &root, const QString &name, qint64 expires,
                        int level = 0)
{
    RecordMsg r;
    r.expires = quint64(expires);
    r.file.emplace();
    r.file->root = root;
    r.file->size = 1000;
    r.file->name = name;
    r.file->sources = 1;
    SignedMsg s;
    s.body = r.encode();
    s.sigs = {{1, who.sign(signedInput(Kind::Keyword, keywordTarget(word, level), s.body))}};
    return s;
}

// one request, its answer
struct Asked {
    int type = 0;
    QByteArray body;
    bool done = false;
};
Asked ask(Node *from, QuicConn *to, Msg type, const QByteArray &body)
{
    Asked a;
    from->request(to, type, body, 5000, [&a](int t, const QByteArray &b) { a.type = t; a.body = b; a.done = true; });
    for (int i = 0; i < 200 && !a.done; ++i) QTest::qWait(25);
    return a;
}

QPointer<QuicConn> connectTo(Node *from, const Contact &to)
{
    QPointer<QuicConn> c;
    from->reach(PeerAddr{to.id, to.ep, {}}, [&](QuicConn *x) { c = x; });
    for (int i = 0; i < 400 && !(c && from->session(c) && from->session(c)->helloDone); ++i) QTest::qWait(25);
    return c;
}

} // namespace

class TstEd3kRouter : public QObject {
    Q_OBJECT
private slots:
    // 2, 9.3, 9.4: a router reachable from outside says ROUTER and RELAY, relays for leaves behind a router and
    // probes for reach tests; no longer reachable, it drops all of it on new connections
    void routerRole()
    {
        Router r;
        auto leaf = leafNode();
        QPointer<QuicConn> c = connectTo(leaf.get(), r.contact);
        QVERIFY(c);
        QCOMPARE(leaf->session(c)->hello.caps, quint64(CapRouter | CapRelay));
        QTRY_COMPARE_WITH_TIMEOUT(leaf->kad()->contacts(), 1, 5000);
        // as B of a reach test: one PROBE to the endpoint A names, 2 a minute per address
        ReachTestMsg f;
        f.targetId = leaf->id();
        f.targetEp = leaf->adopted().wire();
        f.nonce = 0x1234567890abcdefULL;
        QSignalSpy probes(leaf.get(), &Node::probeSeen);
        Asked a = ask(leaf.get(), c, Msg::ReachTest, f.encode());
        ReachTestMsg got;
        QCOMPARE(a.type, int(Msg::ReachTest));
        QVERIFY(got.parse(a.body) && got.ok);
        QTRY_COMPARE_WITH_TIMEOUT(probes.size(), 1, 5000);
        QCOMPARE(probes[0][0].toULongLong(), f.nonce);
        QCOMPARE(r.n->probesSent(), 1);
        a = ask(leaf.get(), c, Msg::ReachTest, f.encode());
        QVERIFY(got.parse(a.body) && got.ok);
        a = ask(leaf.get(), c, Msg::ReachTest, f.encode());
        QCOMPARE(a.type, int(Msg::Error));             // the third within a minute
        QCOMPARE(r.n->probesSent(), 2);
        // relays for a leaf behind a router, and the punch goes through it
        auto closed = leafNode(true), other = leafNode();
        closed->kad()->addSeed(r.contact, true);
        QTRY_COMPARE_WITH_TIMEOUT(closed->relays().size(), 1, 10000);
        QCOMPARE(r.n->relayedLeaves(), 1);
        PeerAddr p;
        p.id = closed->id();
        p.relays = closed->relays();
        QuicConn *punched = nullptr;
        bool called = false;
        other->reach(p, [&](QuicConn *x) { punched = x; called = true; });
        QTRY_VERIFY_WITH_TIMEOUT(called, 20000);
        QVERIFY(punched);
        QCOMPARE(punched->peerId(), closed->id());
        // reachability lost: a new connection sees no ROUTER and no RELAY; no records, no new relay, no PROBE
        r.n->setClosedForTests(true);
        QVERIFY(!r.n->actsAsRouter());
        auto late = leafNode();
        QPointer<QuicConn> lc = connectTo(late.get(), r.contact);
        QVERIFY(lc);
        QCOMPARE(late->session(lc)->hello.caps, quint64(0));
        KadRequestMsg store;
        store.kind = int(Kind::Source);
        store.target = randomBytes(16);
        store.store.emplace();
        store.store->source = PeerRec();
        a = ask(late.get(), lc, Msg::KadRequest, store.encode());
        KadAnswerMsg ka;
        QVERIFY(a.type == int(Msg::KadAnswer) && ka.parse(a.body));
        QVERIFY(!ka.responsible);
        RelayMsg reserve;
        reserve.reserve = true;
        a = ask(late.get(), lc, Msg::Relay, reserve.encode());
        ErrorMsg e;
        QVERIFY(a.type == int(Msg::Error) && e.parse(a.body));
        QCOMPARE(e.code, Err::Unsupported);
        f.targetId = late->id();
        f.targetEp = late->adopted().wire();
        a = ask(late.get(), lc, Msg::ReachTest, f.encode());
        ReachTestMsg declined;
        QCOMPARE(a.type, int(Msg::ReachTest));
        QVERIFY(declined.parse(a.body) && !declined.ok);
        QCOMPARE(r.n->relayedLeaves(), 1);             // the slot it held stays with its connection
        r.n->setClosedForTests(false);                 // reachable again: on the next connection
        auto back = leafNode();
        QPointer<QuicConn> bc = connectTo(back.get(), r.contact);
        QVERIFY(bc);
        QCOMPARE(back->session(bc)->hello.caps, quint64(CapRouter | CapRelay));
    }

    // 9.4: all relay slots taken: BUSY, and RELAY is cleared in Hello until one is free; behind a NAT, no ROUTER
    void relaySlotsAndClosedRouter()
    {
        Router r(1);
        auto l1 = leafNode(true), l2 = leafNode(true);
        l1->kad()->addSeed(r.contact, true);
        QTRY_COMPARE_WITH_TIMEOUT(l1->relays().size(), 1, 10000);
        QPointer<QuicConn> c = connectTo(l2.get(), r.contact);
        QVERIFY(c);
        QCOMPARE(l2->session(c)->hello.caps, quint64(CapRouter));
        RelayMsg reserve;
        reserve.reserve = true;
        const Asked a = ask(l2.get(), c, Msg::Relay, reserve.encode());
        ErrorMsg e;
        QVERIFY(a.type == int(Msg::Error) && e.parse(a.body));
        QCOMPARE(e.code, Err::Busy);
        // a router behind a NAT says nothing of it
        Router hidden(16, true);
        auto l3 = leafNode();
        QPointer<QuicConn> h = connectTo(l3.get(), hidden.contact);
        QVERIFY(h);
        QCOMPARE(l3->session(h)->hello.caps, quint64(0));
        QCOMPARE(l3->kad()->contacts(), 0);
    }

    // 10.3: responsible while fewer than K known contacts are closer to the target than its own routing ID
    void responsibility()
    {
        Router r;
        Kad *k = r.n->kad();
        const QByteArray own = k->ownRoutingForTests();
        QByteArray opposite = own;
        for (char &ch : opposite) ch = char(~ch);           // as far from the own routing ID as can be
        QVERIFY(k->responsibleFor(opposite));
        for (int i = 0; i < 10; ++i) k->insertForTests({randomBytes(16), Endpoint::parse(QString("127.0.0.%1:%2").arg(2 + i).arg(5000 + i))});
        QCOMPARE(k->contacts(), 10);
        QVERIFY(!k->responsibleFor(opposite));              // ten closer to it
        QVERIFY(k->responsibleFor(own));
        auto leaf = leafNode();
        QVERIFY(!leaf->kad()->responsibleFor(own));        // a leaf never is
    }

    // a leaf publishes to a router, another finds the file and its source there, with no index node
    void publishAndSearchAtARouter()
    {
        Router r;
        User a, b;
        const QByteArray content = randomBytes(300000);
        a.p->setSharedFiles({a.lib.add("Big.Buck.Bunny.router.mkv", content)});
        a.p->start();
        b.p->start();
        a.p->addServer(nodeLink(r.contact), {});
        b.p->addServer(nodeLink(r.contact), {});
        QVERIFY(r.n->kad()->records());               // a router keeps records
        QTRY_COMPARE_WITH_TIMEOUT(r.n->kad()->records()->sources(), 1, 30000);
        const auto under = [&](const char *word) {     // keywords go out one by one
            KadAnswerMsg x;
            r.n->kad()->records()->findFiles(keywordTarget(word), {}, &x, QDateTime::currentSecsSinceEpoch());
            return int(x.files.size());
        };
        QTRY_COMPARE_WITH_TIMEOUT(under("router"), 1, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(b.p->node()->kad()->contacts() == 1, 10000);
        QSignalSpy hits(b.p.get(), &NetworkPlugin::searchHits), done(b.p.get(), &NetworkPlugin::searchDone);
        SearchQuery q;
        q.id = 3;
        q.text = "bunny router";
        b.p->search(q);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 20000);
        QCOMPARE(hits.size(), 1);
        QSignalSpy found(b.p.get(), &NetworkPlugin::sourcesFound);
        FileHashes h;
        h.blake3 = mx::hash::Blake3::hash(content);
        b.p->findSources("d", h, content.size(), {});
        QTRY_COMPARE_WITH_TIMEOUT(found.size(), 1, 20000);
    }

    // 10.3 order of checks at a router: level only for KEYWORD searches; load in every KEYWORD answer; other
    // kinds of version 1 declined record by record; over the rate per kind BUSY per record, Error for a search;
    // over what the node answers in a minute, Error{BUSY}
    void answersOfARouter()
    {
        Router r;
        auto leaf = leafNode();
        QPointer<QuicConn> c = connectTo(leaf.get(), r.contact);
        QVERIFY(c);
        const auto answer = [&](const QByteArray &req, KadAnswerMsg *out) {
            const Asked a = ask(leaf.get(), c, Msg::KadRequest, req);
            if (out) *out = KadAnswerMsg();
            return a.type == int(Msg::KadAnswer) && (!out || out->parse(a.body)) ? 0 : a.type;
        };
        KadRequestMsg src;
        src.kind = int(Kind::Source);
        src.target = randomBytes(16);
        src.level = 16;                                // ignored for SOURCE
        src.store.emplace();
        src.store->source = PeerRec();
        KadAnswerMsg a;
        QCOMPARE(answer(src.encode(), &a), 0);
        QVERIFY(a.responsible);
        QCOMPARE(a.results.value(0, 0), quint64(Stored));
        QCOMPARE(r.n->kad()->records()->sources(), 1);
        KadRequestMsg kw;
        kw.kind = int(Kind::Keyword);
        kw.target = keywordTarget("commonword");
        QCOMPARE(answer(kw.encode(), &a), 0);           // contacts only: responsible, with load
        QVERIFY(a.responsible);
        QCOMPARE(a.load, 0u);
        kw.search.emplace();
        kw.level = 16;
        QCOMPARE(answer(kw.encode(), &a), 0);
        QVERIFY(!a.responsible);                       // a KEYWORD search above level 15
        kw.level = 0;
        const auto id = Identity::generate();
        kw.search.reset();
        kw.store.emplace();
        kw.store->signer = id->publicKey();
        kw.store->files = {keywordRecord(*id, "commonword", randomBytes(32), "commonword one.dat", QDateTime::currentSecsSinceEpoch() + 3600)};
        r.n->kad()->records()->levelSize = 4;
        QCOMPARE(answer(kw.encode(), &a), 0);
        QCOMPARE(a.results.value(0, 9), quint64(Stored));
        QCOMPARE(a.load, 25u);                         // one file of four
        KadRequestMsg only;
        only.kind = int(Kind::Keyword);
        only.target = keywordTarget("commonword");
        QCOMPARE(answer(only.encode(), &a), 0);         // contacts only: load and spill all the same (10.8)
        QVERIFY(a.responsible);
        QCOMPARE(a.load, 25u);
        kw.level = 16;
        kw.target = keywordTarget("commonword", 16);
        QCOMPARE(answer(kw.encode(), &a), 0);
        QCOMPARE(a.results.value(0, 9), quint64(Rejected));
        // a kind of an extension (ALIAS, 13): two records, both declined; none: MALFORMED
        PbWriter store;
        store.bytes(11, "one");
        store.bytes(11, "two");
        PbWriter req;
        req.bytes(1, randomBytes(16));
        req.num(3, 13);
        req.alwaysBytes(5, store.out);
        QCOMPARE(answer(req.out, &a), 0);
        QVERIFY(a.responsible);
        QCOMPARE(a.results, QList<quint64>({quint64(Declined), quint64(Declined)}));
        PbWriter empty;
        empty.bytes(1, randomBytes(16));
        empty.num(3, 13);
        empty.alwaysBytes(5, QByteArray());
        QCOMPARE(answer(empty.out, nullptr), int(Msg::Error));
        // over the rate of one kind: a store BUSY for every record, a search Error{BUSY}
        r.n->kad()->maxPerKind = 0;
        src.target = randomBytes(16);
        src.level = 0;
        QCOMPARE(answer(src.encode(), &a), 0);
        QCOMPARE(a.results.value(0, 9), quint64(BusyResult));
        KadRequestMsg find;
        find.kind = int(Kind::Source);
        find.target = src.target;
        find.search.emplace();
        QCOMPARE(answer(find.encode(), nullptr), int(Msg::Error));
        // what the router answers in a minute: records no more, contacts still (routing never starves)
        r.n->kad()->maxPerKind = 1000;
        r.n->kad()->maxAnswers = 0;
        QCOMPARE(answer(find.encode(), nullptr), int(Msg::Error));
        find.search.reset();
        QCOMPARE(answer(find.encode(), &a), 0);
        // an index node without ROUTER answers kinds it does not keep as a non-responsible node (11)
        IndexNode index;
        QPointer<QuicConn> ic = connectTo(leaf.get(), index.contact);
        QVERIFY(ic);
        c = ic;
        QCOMPARE(answer(req.out, &a), 0);
        QVERIFY(!a.responsible);
    }

    // 10.3 "Paging": by H("ed3k v1 page", salt || ...) with the node's own random salt, not by root or node ID
    void pagingBySalt()
    {
        RecordStore s(false);
        const QByteArray salt = randomBytes(32);
        s.setPageSaltForTests(salt);
        const qint64 t = QDateTime::currentSecsSinceEpoch();
        const QByteArray target = keywordTarget("commonword");
        QList<QPair<QByteArray, QByteArray>> want;     // page key, root
        for (int i = 0; i < 150; ++i) {
            const auto id = Identity::generate();
            const QByteArray root = randomBytes(32);
            QCOMPARE(s.putKeyword(target, 0, keywordRecord(*id, "commonword", root, QString("commonword %1.dat").arg(i), t + 3600),
                                  id->publicKey(), site(i % 200, 1 + i / 200), t),
                     Stored);
            want << qMakePair(H("ed3k v1 page", salt + root + id->publicKey(), 16), root);
        }
        std::sort(want.begin(), want.end());
        KadAnswerMsg a;
        s.findFiles(target, {}, &a, t);
        QCOMPARE(a.files.size(), 100);
        QVERIFY(a.more);
        RecordMsg rec;
        for (int i = 0; i < 100; ++i) {
            QVERIFY(rec.parse(a.files[i].body));
            QCOMPARE(rec.file->root, want[i].second);
        }
        QueryMsg q;
        q.offset = 100;
        KadAnswerMsg b;
        s.findFiles(target, q, &b, t);
        QCOMPARE(b.files.size(), 50);
        QVERIFY(!b.more);
        QVERIFY(rec.parse(b.files[0].body));
        QCOMPARE(rec.file->root, want[100].second);
        // sources by node ID
        const QByteArray file = randomBytes(16);
        QList<QPair<QByteArray, QByteArray>> nodes;
        for (int i = 0; i < 30; ++i) {
            const QByteArray id = randomBytes(16);
            PeerRec p;
            p.ep4 = site(i).wire();
            QCOMPARE(s.putSource(file, id, p, {}, site(i), t), Stored);
            nodes << qMakePair(H("ed3k v1 page", salt + id, 16), id);
        }
        std::sort(nodes.begin(), nodes.end());
        KadAnswerMsg c;
        s.findSources(file, 0, &c, t);
        QCOMPARE(c.sources.size(), 30);
        for (int i = 0; i < 30; ++i) QCOMPARE(c.sources[i].id, nodes[i].second);
    }

    // 10.8 store rules (review bug 10): a Store with signer never takes another publisher's place of another site;
    // a renewal from a new site counts at that site; a source renewal from a new host at its limit is REJECTED
    // and the held record stays
    void storeRules()
    {
        RecordStore s(false);
        const qint64 t = QDateTime::currentSecsSinceEpoch();
        const QByteArray target = keywordTarget("commonword"), root = randomBytes(32);
        QList<std::shared_ptr<Identity>> ids;
        for (int i = 0; i < 5; ++i) ids << Identity::generate();
        const auto put = [&](int who, const Endpoint &from, bool signer = false, qint64 expires = 3600) {
            return s.putKeyword(target, 0, keywordRecord(*ids[who], "commonword", root, "commonword x.dat", t + expires),
                                ids[who]->publicKey(), from, t, signer);
        };
        for (int i = 0; i < 3; ++i) QCOMPARE(put(i, site(i)), Stored);
        QCOMPARE(put(3, site(3), true), Rejected);      // with signer: no place of another publisher of another site
        QCOMPARE(put(3, site(3)), Stored);              // without: the least fresh goes (rule 3)
        QCOMPARE(put(4, site(3), true), Stored);        // its own site's place (rule 2)
        // a file counts for a site while a kept record of it has that site: rule 1 from a new site at its limit
        s.filesPerSite = 1;
        const QByteArray other = randomBytes(32);
        QCOMPARE(s.putKeyword(target, 0, keywordRecord(*ids[0], "commonword", other, "commonword y.dat", t + 3600),
                              ids[0]->publicKey(), site(9), t),
                 Stored);
        QCOMPARE(put(1, site(9), false, 7200), Rejected);   // renewal of publisher 1 from site 9, which is full
        QCOMPARE(put(1, site(1), false, 7200), Stored);     // from its own site it renews
        // sources: 8 a host per file; a renewal from a new host counts there
        const QByteArray file = randomBytes(16);
        PeerRec p;
        for (int i = 0; i < 8; ++i) QCOMPARE(s.putSource(file, randomBytes(16), p, {}, site(20, 1), t), Stored);
        const QByteArray mover = randomBytes(16);
        QCOMPARE(s.putSource(file, mover, p, "name", site(21, 1), t), Stored);
        QCOMPARE(s.putSource(file, mover, p, "moved", site(20, 1), t), Rejected);
        KadAnswerMsg a;
        s.findSources(file, 0, &a, t);
        QVERIFY(a.fileNames.contains("name"));
        QCOMPARE(s.putSource(file, mover, p, "again", site(21, 1), t), Stored);
    }

    // 10.8: the level size: FULL for a new file, a held one renewed; spill set for the record lifetime; load;
    // review item "ext empty, exts set": a name without extension does not match; a whole store out of bytes: BUSY
    void loadSpillAndBounds()
    {
        RecordStore s(false);
        s.levelSize = 2;
        const qint64 t = QDateTime::currentSecsSinceEpoch();
        const QByteArray target = keywordTarget("commonword");
        const auto id = Identity::generate();
        const QByteArray r1 = randomBytes(32), r2 = randomBytes(32), r3 = randomBytes(32);
        const auto put = [&](const QByteArray &root, const QString &name, qint64 expires = 3600) {
            return s.putKeyword(target, 0, keywordRecord(*id, "commonword", root, name, t + expires), id->publicKey(), site(1), t);
        };
        QCOMPARE(put(r1, "commonword one.mkv"), Stored);
        QCOMPARE(s.load(target), 50u);
        QVERIFY(!s.spill(target, int(Kind::Keyword), t));
        QCOMPARE(put(r2, "commonword two"), Stored);
        QCOMPARE(put(r3, "commonword three.mkv"), Full);
        QCOMPARE(put(r1, "commonword one.mkv", 7200), Stored);   // a held file is renewed while full
        QCOMPARE(s.load(target), 100u);
        QVERIFY(s.spill(target, int(Kind::Keyword), t));
        QVERIFY(s.spill(target, int(Kind::Keyword), t + 23 * 3600));
        QVERIFY(!s.spill(target, int(Kind::Keyword), t + 25 * 3600));
        QueryMsg q;
        q.exts = {"mkv", "avi"};
        KadAnswerMsg a;
        s.findFiles(target, q, &a, t);
        QCOMPARE(a.files.size(), 1);                   // not the one without an extension
        // bytes: the store as a whole is out of room
        RecordStore small(false);
        small.maxBytes = 2000;
        int stored = 0;
        StoreResult last = Stored;
        for (int i = 0; i < 20 && last == Stored; ++i) {
            last = small.putSource(randomBytes(16), randomBytes(16), PeerRec(), QString(200, 'n'), site(i), t);
            stored += last == Stored;
        }
        QCOMPARE(last, BusyResult);
        QVERIFY(stored > 0 && small.bytes() <= 2000);
        small.expire(t + 6 * 3600);
        QCOMPARE(small.bytes(), qint64(0));
        QCOMPARE(small.records(), 0);
    }

    // review item "counters wiped at 5000 hosts": windows end per key; many keys never wipe one that is over
    void rateCounter()
    {
        RateCounter r;
        const qint64 t = Node::now();
        for (int i = 0; i < 601; ++i) r.add("flood", t);
        for (int i = 0; i < 6000; ++i) r.add(QByteArray::number(i), t + 1);
        QCOMPARE(r.add("flood", t + 2), qint64(602));
        QCOMPARE(r.count("flood", t + 3), qint64(602));
        QCOMPARE(r.add("flood", t + 60001), qint64(1)); // a new minute
        for (int i = 0; i < 1001; ++i) r.add("x" + QByteArray::number(i), t + 130000);
        QVERIFY(r.size() < 1100);                      // the ended windows are gone
    }

    // review of fdcbe51, 1: as B, a host asking for PROBEs is cut off after 20 a minute whatever targets it names;
    // the counters hold a key per asking host and PROBE, not a list per request
    void proberFlood()
    {
        Router r;
        auto leaf = leafNode();
        QPointer<QuicConn> c = connectTo(leaf.get(), r.contact);
        QVERIFY(c);
        QTRY_COMPARE_WITH_TIMEOUT(leaf->kad()->contacts(), 1, 5000);
        int ok = 0, busy = 0;
        for (int i = 0; i < 25; ++i) {
            ReachTestMsg f;
            f.targetId = randomBytes(16);
            f.targetEp = Endpoint::parse(QString("127.0.%1.%2:4999").arg(10 + i / 200).arg(1 + i % 200)).wire();
            f.nonce = quint64(i + 1);
            const Asked a = ask(leaf.get(), c, Msg::ReachTest, f.encode());
            ReachTestMsg got;
            if (a.type == int(Msg::ReachTest) && got.parse(a.body) && got.ok) ++ok;
            else if (a.type == int(Msg::Error)) ++busy;
        }
        QCOMPARE(ok, 20);
        QCOMPARE(busy, 5);
        QCOMPARE(r.n->probesSent(), 20);
        QVERIFY(r.n->rateKeysForTests() < 40);
    }

    // review of fdcbe51, 2: records are counted, not requests; bounds and OLDER cost no signature check; the
    // checks of a minute are bounded over all hosts; FULL only for a valid record
    void signatureChecksLast()
    {
        Router r;
        auto leaf = leafNode();
        QPointer<QuicConn> c = connectTo(leaf.get(), r.contact);
        QVERIFY(c);
        RecordStore *s = r.n->kad()->records();
        const qint64 t = QDateTime::currentSecsSinceEpoch();
        const auto id = Identity::generate();
        const auto store = [&](int n, int first) {
            KadRequestMsg kw;
            kw.kind = int(Kind::Keyword);
            kw.target = keywordTarget("commonword");
            kw.store.emplace();
            kw.store->signer = id->publicKey();
            for (int i = 0; i < n; ++i)
                kw.store->files << keywordRecord(*id, "commonword", randomBytes(32), QString("commonword %1.dat").arg(first + i), t + 3600);
            const Asked a = ask(leaf.get(), c, Msg::KadRequest, kw.encode());
            KadAnswerMsg x;
            if (a.type != int(Msg::KadAnswer) || !x.parse(a.body)) return QList<quint64>();
            return x.results;
        };
        r.n->kad()->maxRecordsPerHost = 5;
        QCOMPARE(store(4, 0), QList<quint64>(4, quint64(Stored)));
        QCOMPARE(s->verified(), 4);
        QCOMPARE(store(2, 10), QList<quint64>(2, quint64(BusyResult)));   // 6 records this minute
        QCOMPARE(s->verified(), 4);                    // and none checked
        // in the store itself
        RecordStore m(false);
        int allowed = 100;
        m.mayVerify = [&](const QByteArray &) { return allowed-- > 0; };
        const QByteArray target = keywordTarget("commonword"), root = randomBytes(32);
        const SignedMsg rec = keywordRecord(*id, "commonword", root, "commonword x.dat", t + 3600);
        QCOMPARE(m.putKeyword(target, 0, rec, id->publicKey(), site(1), t), Stored);
        QCOMPARE(m.verified(), 1);
        QCOMPARE(m.putKeyword(target, 0, rec, id->publicKey(), site(1), t), Older);   // byte for byte again
        QCOMPARE(m.verified(), 1);
        m.filesPerSite = 1;                            // site 1 has its file: another one is over the bound
        const auto other = Identity::generate();
        QCOMPARE(m.putKeyword(target, 0, keywordRecord(*other, "commonword", randomBytes(32), "commonword y.dat", t + 3600),
                              other->publicKey(), site(1), t),
                 Rejected);
        QCOMPARE(m.verified(), 1);
        SignedMsg bad = keywordRecord(*other, "commonword", randomBytes(32), "commonword z.dat", t + 3600);
        bad.sigs[0].sig[5] = char(bad.sigs[0].sig[5] ^ 1);
        QCOMPARE(m.putKeyword(target, 0, bad, other->publicKey(), site(2), t), Rejected);
        QCOMPARE(m.verified(), 2);
        m.levelSize = 1;                               // full: a bad record gets no FULL and sets no spill
        QCOMPARE(m.putKeyword(target, 0, bad, other->publicKey(), site(2), t), Rejected);
        QVERIFY(!m.spill(target, int(Kind::Keyword), t));
        allowed = 0;                                   // the checks of this minute are used up
        QCOMPARE(m.putKeyword(target, 0, keywordRecord(*other, "commonword", randomBytes(32), "commonword w.dat", t + 3600),
                              other->publicKey(), site(3), t),
                 BusyResult);
        QCOMPARE(m.verified(), 3);
        // the router bounds checks over all hosts by itself
        r.n->kad()->maxRecordsPerHost = 1000;
        r.n->kad()->maxVerifies = 0;
        QCOMPARE(store(1, 20), QList<quint64>({quint64(BusyResult)}));
    }

    // review of 446d319, 3: each host its share of the signature checks, so a few hosts cannot use them all;
    // a host that sends 3 bad signatures in a minute stores nothing for 10 minutes
    void signatureChecksPerHost()
    {
        Router r;
        auto l1 = leafNode(), l2 = leafNode(false, QHostAddress("127.0.1.1"));    // another host
        if (!l2) QSKIP("needs the loopback address 127.0.1.1");
        QPointer<QuicConn> c1 = connectTo(l1.get(), r.contact), c2 = connectTo(l2.get(), r.contact);
        QVERIFY(c1 && c2);
        Kad *k = r.n->kad();
        QCOMPARE(k->verifiesPerHost(), 3000 / 8);
        const qint64 t = QDateTime::currentSecsSinceEpoch();
        const auto id = Identity::generate();
        int named = 0;
        const auto store = [&](Node *leaf, QuicConn *c, int n, bool bad, int *error = nullptr) {
            KadRequestMsg kw;
            kw.kind = int(Kind::Keyword);
            kw.target = keywordTarget("commonword");
            kw.store.emplace();
            kw.store->signer = id->publicKey();
            for (int i = 0; i < n; ++i) {
                SignedMsg rec = keywordRecord(*id, "commonword", randomBytes(32), QString("commonword %1.dat").arg(named++), t + 3600);
                if (bad) rec.sigs[0].sig[5] = char(rec.sigs[0].sig[5] ^ 1);
                kw.store->files << rec;
            }
            const Asked a = ask(leaf, c, Msg::KadRequest, kw.encode());
            KadAnswerMsg x;
            ErrorMsg e;
            if (error) *error = a.type == int(Msg::Error) && e.parse(a.body) ? int(e.code) : -1;
            if (a.type != int(Msg::KadAnswer) || !x.parse(a.body)) return QList<quint64>();
            return x.results;
        };
        k->maxVerifiesPerHost = 3;
        QCOMPARE(store(l1.get(), c1, 4, false), QList<quint64>({Stored, Stored, Stored, BusyResult}));
        QCOMPARE(store(l2.get(), c2, 2, false), QList<quint64>(2, quint64(Stored)));   // the other host has its own
        k->maxVerifiesPerHost = 100;
        QCOMPARE(store(l2.get(), c2, 2, true), QList<quint64>(2, quint64(Rejected)));
        QCOMPARE(store(l2.get(), c2, 1, false), QList<quint64>({Stored}));             // two bad: not yet
        QCOMPARE(store(l2.get(), c2, 1, true), QList<quint64>({Rejected}));
        QVERIFY(k->storesBlockedFor(groupKey(Endpoint{QByteArray::fromHex("7f000101"), 1}, Group::Host)) > 9 * 60000);
        QCOMPARE(k->storesBlockedFor(groupKey(Endpoint{QByteArray::fromHex("7f000001"), 1}, Group::Host)), qint64(0));
        int error = 0;
        QVERIFY(store(l2.get(), c2, 1, false, &error).isEmpty());                      // the third: blocked
        QCOMPARE(error, int(Err::Busy));
        QCOMPARE(store(l1.get(), c1, 1, false), QList<quint64>({Stored}));             // the other host is not
    }

    // review of fdcbe51, 3: the bytes of record answers follow the upload limit, in all and per host; contacts
    // are answered whatever records took; the total of the last minute is kept as answers go
    void answerBudget()
    {
        Router r;
        Kad *k = r.n->kad();
        QCOMPARE(k->answerBytesPerMinute(), qint64(4 * 1024 * 1024));    // no limit: a modest amount
        int limit = 100 * 1024;
        k->upLimit = [&] { return limit; };
        QCOMPARE(k->answerBytesPerMinute(), qint64(100 * 1024 * 60 / 5)); // a fifth of the limit
        QCOMPARE(k->answerBytesPerHost(), qint64(100 * 1024 * 60 / 5 / 8));
        limit = 2 * 1024;
        QCOMPARE(k->answerBytesPerMinute(), qint64(256 * 1024));          // the least
        QCOMPARE(k->answerBytesPerHost(), qint64(64 * 1024));
        auto l1 = leafNode(), l2 = leafNode(false, QHostAddress("127.0.1.1"));    // another host
        if (!l2) QSKIP("needs the loopback address 127.0.1.1");
        QPointer<QuicConn> c1 = connectTo(l1.get(), r.contact), c2 = connectTo(l2.get(), r.contact);
        QVERIFY(c1 && c2);
        KadRequestMsg find;
        find.kind = int(Kind::Source);
        find.target = randomBytes(16);
        find.search.emplace();
        KadRequestMsg route = find;
        route.search.reset();
        const qint64 before = k->answeredBytes();
        Asked a = ask(l1.get(), c1, Msg::KadRequest, find.encode());
        QCOMPARE(a.type, int(Msg::KadAnswer));
        QCOMPARE(k->answeredBytes() - before, qint64(a.body.size()));
        k->maxAnswerBytesPerHost = 1;                  // the first host has had its share
        QCOMPARE(ask(l1.get(), c1, Msg::KadRequest, find.encode()).type, int(Msg::Error));
        QCOMPARE(ask(l1.get(), c1, Msg::KadRequest, route.encode()).type, int(Msg::KadAnswer));   // routing goes on
        QCOMPARE(ask(l2.get(), c2, Msg::KadRequest, find.encode()).type, int(Msg::KadAnswer));    // another host too
        k->maxAnswerBytes = k->answeredBytes();        // and all of them
        QCOMPARE(ask(l2.get(), c2, Msg::KadRequest, find.encode()).type, int(Msg::Error));
        QCOMPARE(ask(l2.get(), c2, Msg::KadRequest, route.encode()).type, int(Msg::KadAnswer));
    }

    // review of fdcbe51, 6 (store rule 2): a record that takes its own site's place leaves that site's count
    // of files as it was, so it is not REJECTED at the site's bound
    void ruleTwoAtTheSiteBound()
    {
        RecordStore s(false);
        s.filesPerSite = 1;
        s.maxPerSite = 1;
        const qint64 t = QDateTime::currentSecsSinceEpoch();
        const QByteArray target = keywordTarget("commonword"), root = randomBytes(32);
        const auto p0 = Identity::generate(), p1 = Identity::generate();
        QCOMPARE(s.putKeyword(target, 0, keywordRecord(*p0, "commonword", root, "commonword x.dat", t + 3600), p0->publicKey(), site(1), t),
                 Stored);
        QCOMPARE(s.putKeyword(target, 0, keywordRecord(*p1, "commonword", root, "commonword x.dat", t + 3600), p1->publicKey(), site(1), t),
                 Stored);
        QCOMPARE(s.records(), 1);
        KadAnswerMsg a;
        s.findFiles(target, {}, &a, t);
        QCOMPARE(a.keys, QList<QByteArray>({p1->publicKey()}));
    }

    // review of fdcbe51, 7: what the store counts is what the records take in the heap; a desktop router keeps
    // a few tens of MiB at most
    void storeMemory()
    {
        Router r;
        QVERIFY(r.n->kad()->records()->maxBytes <= 32 * 1024 * 1024);
        QVERIFY(r.n->kad()->records()->maxRecords <= 100000);
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
        // records as they come in Stores, each with its own bytes: one keyword with 1000 files and 300 keywords
        // with 10, sources of 2000 files (two each)
        const qint64 t = QDateTime::currentSecsSinceEpoch();
        const auto id = Identity::generate();
        QList<QByteArray> files;
        for (int i = 0; i < 2000; ++i) files << randomBytes(16);
        RecordStore s(false);
        s.filesPerKey = 100000;
        s.maxPerHost = s.maxPerSite = 1000000;
        const auto heapNow = [] { return qint64(mallinfo2().uordblks); };
        const qint64 before = heapNow();
        for (int i = 0; i < 4000; ++i) {
            QString w = QStringLiteral("alpha");
            for (int k = i < 1000 ? 0 : i % 300 + 1; k > 0; k /= 26) w += QChar('a' + k % 26);
            const SignedMsg rec = keywordRecord(*id, w, randomBytes(32), QString("%1 file number %2 of the test.mkv").arg(w).arg(i), t + 3600);
            const QByteArray key(id->publicKey().constData(), 32);
            QCOMPARE(s.putKeyword(keywordTarget(w), 0, rec, key, site(i % 200, 1 + i / 200), t), Stored);
        }
        PeerRec p;
        for (int i = 0; i < 4000; ++i) {
            p.ep4 = site(i % 200, 1 + i / 200).wire();
            QCOMPARE(s.putSource(files[i % 2000], randomBytes(16), p, QString("file name %1.mkv").arg(i), site(i % 200, 1 + i / 200), t),
                     Stored);
        }
        const qint64 used = heapNow() - before;
        qInfo() << "heap" << used << "counted" << s.bytes() << "records" << s.records();
        QVERIFY2(s.bytes() >= used * 8 / 10 && s.bytes() <= used * 13 / 10,
                 qPrintable(QString("counted %1, heap %2").arg(s.bytes()).arg(used)));
#endif
    }

    // review of fdcbe51, 8: a router whose role changes stores its Peer record again (addressChanged), when it
    // gains the role as when it loses it
    void roleChangeRepublishes()
    {
        Router r;
        QSignalSpy changed(r.n.get(), &Node::addressChanged);
        QVERIFY(r.n->actsAsRouter());
        QTRY_COMPARE_WITH_TIMEOUT(changed.size(), 1, 5000);          // it became a router
        r.n->setClosedForTests(true);
        QTRY_COMPARE_WITH_TIMEOUT(changed.size(), 2, 5000);
        r.n->setClosedForTests(false);
        QTRY_COMPARE_WITH_TIMEOUT(changed.size(), 3, 5000);
    }

    // review of fdcbe51, 8: a reach test without PROBE brings the next one forward, so a router that lost its
    // open port knows it within minutes; a router tests itself every 20 min, not every hour
    void failedReachTestComesBackSoon()
    {
        Node::Options o;
        o.network = kNet;
        o.testAnyAddress = true;
        o.router = true;
        Node n(Identity::generate(), o);
        auto *ns = new QUdpSocket;
        QVERIFY(ns->bind(QHostAddress::LocalHost, 0));
        n.start(ns);
        Router b, forwarder;
        forwarder.n->kad()->insertForTests(b.contact);           // the prober it asks
        QPointer<QuicConn> c;
        n.reach(PeerAddr{forwarder.n->id(), forwarder.n->adopted(), {}}, [&](QuicConn *x) { c = x; });
        QTRY_VERIFY_WITH_TIMEOUT(c, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(n.actsAsRouter(), 5000);
        n.dropProbesForTests(true);                    // a NAT drops what nobody asked for now
        n.askReachTestForTests();
        QVERIFY(n.nextReachTestIn() > 15 * 60000 && n.nextReachTestIn() <= 20 * 60000);
        QTRY_VERIFY_WITH_TIMEOUT(b.n->probesSent() == 1, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(n.nextReachTestIn() <= 60000, 10000);
    }

    // review of 446d319, 2: a node that is not open (behind a NAT) never gets a PROBE: it tests hourly as
    // before (9.2), not every minute
    void closedNodeTestsHourly()
    {
        Node::Options o;
        o.network = kNet;
        o.testAnyAddress = true;
        Node n(Identity::generate(), o);
        auto *ns = new QUdpSocket;
        QVERIFY(ns->bind(QHostAddress::LocalHost, 0));
        n.start(ns);
        n.setClosedForTests(true);
        QVERIFY(n.nat() != Node::NatOpen);
        Router b, forwarder;
        forwarder.n->kad()->insertForTests(b.contact);
        QPointer<QuicConn> c;
        n.reach(PeerAddr{forwarder.n->id(), forwarder.n->adopted(), {}}, [&](QuicConn *x) { c = x; });
        QTRY_VERIFY_WITH_TIMEOUT(c, 10000);
        n.dropProbesForTests(true);
        n.askReachTestForTests();
        QVERIFY(n.nextReachTestIn() > 55 * 60000);
        QTRY_VERIFY_WITH_TIMEOUT(b.n->probesSent() == 1, 10000);
        QTest::qWait(6000);                             // the 5 s for the PROBE are over
        QVERIFY2(n.nextReachTestIn() > 50 * 60000, qPrintable(QString::number(n.nextReachTestIn())));
    }

    // 11 with keyword-load.md 3 and 4: at an index node a full level moves a file one level down; a search
    // follows `spill` there
    void levelsAtTheIndexNode()
    {
        IndexNode index;
        index.n->kad()->records()->levelSize = 2;
        User a, b;
        QList<SharedFile> files;
        QList<QByteArray> roots;
        for (int i = 0; i < 3; ++i) {
            const QByteArray d = randomBytes(1000 + i);
            files << a.lib.add(QString("Levelword part %1.dat").arg(i), d);
            roots << mx::hash::Blake3::hash(d);
        }
        a.p->setSharedFiles(files);
        a.p->start();
        b.p->start();
        a.p->addServer(nodeLink(index.contact), {});
        b.p->addServer(nodeLink(index.contact), {});
        const auto under = [&](int level) {
            KadAnswerMsg x;
            index.n->kad()->records()->findFiles(keywordTarget("levelword", level), {}, &x, QDateTime::currentSecsSinceEpoch());
            return int(x.files.size());
        };
        QTRY_VERIFY_WITH_TIMEOUT(under(0) == 2 && under(1) == 1, 30000);
        int down = 0;
        for (const QByteArray &r : std::as_const(roots)) down += a.p->publisher()->levelOf("levelword", r) == 1;
        QCOMPARE(down, 1);
        down = 0;
        QTRY_COMPARE_WITH_TIMEOUT(b.p->status().state, ConnState::Connected, 10000);
        QSignalSpy hits(b.p.get(), &NetworkPlugin::searchHits), done(b.p.get(), &NetworkPlugin::searchDone);
        SearchQuery q;
        q.id = 5;
        q.text = "levelword";
        b.p->search(q);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 30000);
        for (const auto &h : std::as_const(hits)) down += int(h[1].value<QList<SearchHit>>().size());
        QCOMPARE(down, 3);
    }
};

QTEST_GUILESS_MAIN(TstEd3kRouter)
#include "tst_ed3k_router.moc"
