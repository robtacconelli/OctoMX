// SPDX-License-Identifier: GPL-3.0-or-later
// [ed3kcount-617] ed3k's traffic by kind of message: the counters on both sides of an exchange, their sum against the
// total the plugin gives the rate limiter, the two log lines written after the core's traffic line, and none while
// ed3k is off. Everything on this computer in the named test network; only generated keys, records and files.
#include <QtNetwork/QUdpSocket>
#include <QtTest/QtTest>

#include "core/bandwidth.h"
#include "core/rate_limiter.h"
#include "ed3k_kinds.h"
#include "ed3k_test_util.h"

namespace {

constexpr qint64 kH = 3600;

SignedMsg sign(const Identity &who, Kind kind, const QByteArray &target, const QByteArray &body)
{
    SignedMsg s;
    s.body = body;
    s.sigs = {{1, who.sign(signedInput(kind, target, body))}};
    return s;
}

QByteArray noteBody(qint64 expires)
{
    PbWriter n;
    n.num(1, 4);
    n.str(2, QStringLiteral("a clean copy"));
    return recordBody(quint64(expires), 3, n.out);
}

// a node and what its endpoint gave the traffic callback, the way the plugin takes it for the rate limiter
struct Counted {
    std::shared_ptr<Identity> id = Identity::generate();
    std::unique_ptr<Node> n;
    Contact contact;
    qint64 in = 0, out = 0;
    explicit Counted(bool router, const QSet<int> &decline = {})
    {
        Node::Options o;
        o.network = kNet;
        o.agent = router ? "router" : "leaf";
        o.router = router;
        o.storeNeedsContacts = 1;
        o.declineKinds = decline;
        n = std::make_unique<Node>(id, o);
        n->quic()->traffic = [this](qint64 down, qint64 up) {
            in += down;
            out += up;
        };
        auto *s = new QUdpSocket;
        if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
        n->start(s);
        contact = {n->id(), n->adopted()};
    }
    HeldAndOwn held() const
    {
        HeldAndOwn h;
        if (RecordStore *r = n->kad()->records()) r->heldByKind(h.held, h.heldBytes);
        return h;
    }
    QVariantMap map() const { return counterMap(*n->quic()->counters(), held()); }
    qint64 v(const QString &key) const { return map().value(key).toLongLong(); }
};

QPointer<QuicConn> connectTo(Node *from, const Contact &to)
{
    QPointer<QuicConn> c;
    from->reach(PeerAddr{to.id, to.ep, {}}, [&](QuicConn *x) { c = x; });
    for (int i = 0; i < 400 && !(c && from->session(c) && from->session(c)->helloDone); ++i) QTest::qWait(25);
    return c;
}

// one request; 0 and the answer, or the type of what came instead (an Error: its code in *err)
int ask(Node *from, QuicConn *to, const KadRequestMsg &m, KadAnswerMsg *out, Err *err = nullptr)
{
    int type = 0;
    QByteArray body;
    bool done = false;
    from->request(to, Msg::KadRequest, m.encode(), 5000, [&](int t, const QByteArray &b) { type = t; body = b; done = true; });
    for (int i = 0; i < 200 && !done; ++i) QTest::qWait(25);
    *out = KadAnswerMsg();
    if (type == int(Msg::Error) && err) {
        ErrorMsg e;
        e.parse(body);
        *err = e.code;
    }
    return type == int(Msg::KadAnswer) && out->parse(body) ? 0 : type;
}

// until neither side's wire counts moved for `quietMs`
void settle(const QList<const Counted *> &nodes, int quietMs = 600)
{
    const auto sum = [&] {
        qint64 n = 0;
        for (const Counted *c : nodes) n += c->in + c->out;
        return n;
    };
    QElapsedTimer t;
    t.start();
    qint64 last = sum();
    QElapsedTimer quiet;
    quiet.start();
    while (quiet.elapsed() < quietMs && t.elapsed() < 20000) {
        QTest::qWait(50);
        if (sum() != last) {
            last = sum();
            quiet.restart();
        }
    }
}

// the parts of the traffic line by kind ("name in/out"), as written
struct LinePart { QString name; qint64 in = 0, out = 0; };
QList<LinePart> lineParts(const QString &line, qint64 *allIn, qint64 *allOut)
{
    QList<LinePart> l;
    const qsizetype from = line.indexOf(QLatin1String("bytes in/out: ")), to = line.lastIndexOf(QLatin1String("; datagrams "));
    if (from < 0 || to < 0) return l;
    static const QRegularExpression piece(QStringLiteral("([a-z][a-z.]*) (\\d+)/(\\d+)"));
    for (auto it = piece.globalMatch(line.mid(from, to - from)); it.hasNext();) {
        const auto m = it.next();
        l << LinePart{m.captured(1), m.captured(2).toLongLong(), m.captured(3).toLongLong()};
    }
    static const QRegularExpression all(QStringLiteral("; all (\\d+)/(\\d+)$"));
    const auto m = all.match(line);
    *allIn = m.hasMatch() ? m.captured(1).toLongLong() : -1;
    *allOut = m.hasMatch() ? m.captured(2).toLongLong() : -1;
    return l;
}

// the log while a test runs: "category: message"
QStringList &captured()
{
    static QStringList l;
    return l;
}
void capture(QtMsgType, const QMessageLogContext &ctx, const QString &m)
{
    captured() << QString::fromLatin1(ctx.category ? ctx.category : "default") + QStringLiteral(": ") + m;
}
QStringList ed3kLines()
{
    QStringList out;
    for (const QString &l : captured())
        if (l.startsWith(QLatin1String("mx.ed3k: ed3k traffic by kind")) || l.startsWith(QLatin1String("mx.ed3k: ed3k counts"))) out << l;
    return out;
}

} // namespace

class TstEd3kCount : public QObject {
    Q_OBJECT
    QtMessageHandler m_before = nullptr;
    void listen() { m_before = qInstallMessageHandler(capture); }
    void hear()
    {
        qInstallMessageHandler(m_before);
        m_before = nullptr;
    }
private slots:
    void cleanup()
    {
        if (m_before) qInstallMessageHandler(m_before);       // QtTest's own again
        m_before = nullptr;
    }

    // a leaf looks up, stores a NOTE and a LIVE record at a router, fetches both and searches a keyword; one more Store
    // is DECLINED (the router declines ALIAS) and one request answered BUSY. Each kind moves on both sides by the same
    // bytes, the kinds add up to the total the traffic callback gave, and what is left is QUIC's own
    void kindsOnBothSides()
    {
        Counted r(true, {int(Kind::Alias)}), l(false);
        QPointer<QuicConn> c = connectTo(l.n.get(), r.contact);
        QVERIFY(c);
        // a lookup (10.4) through the router, the one contact the leaf knows
        l.n->kad()->insertForTests(r.contact);
        bool looked = false;
        KadRequestMsg find;
        find.target = randomBytes(16);
        l.n->kad()->lookup(find, {}, [&](const Kad::Result &) { looked = true; });
        QTRY_VERIFY_WITH_TIMEOUT(looked, 10000);
        const qint64 now = QDateTime::currentSecsSinceEpoch();
        KadAnswerMsg a;
        KadRequestMsg note;
        note.kind = int(Kind::Note);
        note.target = randomBytes(16);
        note.store.emplace();
        note.store->note = sign(*l.id, Kind::Note, note.target, noteBody(now + kH));
        QCOMPARE(ask(l.n.get(), c, note, &a), 0);
        QCOMPARE(a.results, QList<quint64>{quint64(Stored)});
        KadRequestMsg live;
        live.kind = int(Kind::Live);
        live.target = randomBytes(16);
        live.store.emplace();
        live.store->source = PeerRec();
        QCOMPARE(ask(l.n.get(), c, live, &a), 0);
        QCOMPARE(a.results, QList<quint64>{quint64(Stored)});
        note.store.reset();
        note.search.emplace();
        QCOMPARE(ask(l.n.get(), c, note, &a), 0);
        QCOMPARE(a.notes.size(), 1);
        live.store.reset();
        live.search.emplace();
        QCOMPARE(ask(l.n.get(), c, live, &a), 0);
        QCOMPARE(a.sources.size(), 1);
        KadRequestMsg word;
        word.kind = int(Kind::Keyword);
        word.target = keywordTarget(QStringLiteral("quorvan"));
        word.search.emplace();
        word.search->all = QStringList{QStringLiteral("zibble")};
        QCOMPARE(ask(l.n.get(), c, word, &a), 0);
        QVERIFY(a.responsible);
        KadRequestMsg alias;
        alias.kind = int(Kind::Alias);
        alias.target = randomBytes(16);
        alias.store.emplace();
        alias.store->aliases = {sign(*l.id, Kind::Alias, alias.target, QByteArray("an alias that is not read"))};
        QCOMPARE(ask(l.n.get(), c, alias, &a), 0);
        QCOMPARE(a.results, QList<quint64>{quint64(Declined)});
        // over the requests a host may send: Error{BUSY} to a routing request
        r.n->kad()->maxPerHost = 0;
        Err err = Err::Unknown;
        QCOMPARE(ask(l.n.get(), c, find, &a, &err), int(Msg::Error));
        QCOMPARE(err, Err::Busy);
        r.n->kad()->maxPerHost = 600;
        settle({&r, &l});

        // the same exchanges and the same stream bytes on both sides
        for (const QString &k : {QStringLiteral("hello"), QStringLiteral("routing"), QStringLiteral("store.note"), QStringLiteral("store.live"),
                                 QStringLiteral("store.alias"), QStringLiteral("fetch.note"), QStringLiteral("fetch.live"), QStringLiteral("search")}) {
            QVERIFY2(l.v("asking." + k) >= 1, qPrintable(k));
            QCOMPARE(l.v("asking." + k), r.v("asked." + k));
            QCOMPARE(l.v("out." + k), r.v("in." + k));
            QCOMPARE(l.v("in." + k), r.v("out." + k));
            QVERIFY2(l.v("in." + k) > 0 && l.v("out." + k) > 0, qPrintable(k));
        }
        for (const QString &k : {QStringLiteral("store.note"), QStringLiteral("store.live"), QStringLiteral("store.alias"),
                                 QStringLiteral("fetch.note"), QStringLiteral("fetch.live"), QStringLiteral("search")})
            QCOMPARE(l.v("asking." + k), 1);
        QCOMPARE(r.v("asking.store.note") + r.v("asking.fetch.note") + r.v("asking.search"), 0);   // the router asked none
        // plausible sizes: a NOTE record (a signature of 64 bytes, its body) goes out, a small answer comes back; its fetch
        // brings the record and the key; LIVE carries an empty Peer
        QVERIFY2(l.v("out.store.note") > 64 + 20 && l.v("out.store.note") < 400, qPrintable(QString::number(l.v("out.store.note"))));
        QVERIFY2(l.v("in.store.note") < 100, qPrintable(QString::number(l.v("in.store.note"))));
        QVERIFY2(l.v("in.fetch.note") > 64 + 32 && l.v("in.fetch.note") < 500, qPrintable(QString::number(l.v("in.fetch.note"))));
        QVERIFY2(l.v("out.store.live") < l.v("out.store.note"), qPrintable(QString::number(l.v("out.store.live"))));
        QVERIFY2(l.v("out.search") > 16, qPrintable(QString::number(l.v("out.search"))));
        // the Hello of the leaf and the router's (agent, addresses): both well under a datagram
        QVERIFY(l.v("out.hello") > 10 && l.v("out.hello") < 300 && r.v("out.hello") > 10 && r.v("out.hello") < 300);
        // what the router holds, records in the Stores, refusals both ways
        QCOMPARE(r.v("held.note"), 1);
        QCOMPARE(r.v("held.live"), 1);
        QVERIFY(r.v("heldBytes.note") > 64 && r.v("heldBytes.live") > 0);
        QCOMPARE(l.v("storeRecordsOut"), 3);
        QCOMPARE(r.v("storeRecordsIn"), 3);
        QCOMPARE(r.v("recordsDeclinedSent"), 1);
        QCOMPARE(l.v("recordsDeclinedReceived"), 1);
        QCOMPARE(r.v("busySent.routing"), 1);
        QCOMPARE(l.v("busyReceived.routing"), 1);
        QCOMPARE(r.v("notResponsibleStores") + r.v("notResponsibleFetches"), 0);
        QVERIFY(r.v("connIn") >= 1 && r.v("inFromNew") >= 1 && l.v("connOut") >= 1 && r.v("nodesSeen") >= 1);
        QCOMPARE(r.v("connInRefused"), 0);

        // the sum: every kind with the wire's own parts is the total the traffic callback gave, both ways; "quic" is
        // what QUIC adds to the stream bytes (headers, AEAD tags, acknowledgements, resends) with the masking
        for (const Counted *x : {&l, &r}) {
            const QVariantMap m = x->map();
            qint64 sum[2] = {}, kinds[2] = {};
            for (auto it = m.cbegin(); it != m.cend(); ++it) {
                const bool in = it.key().startsWith(QLatin1String("in.")), out = it.key().startsWith(QLatin1String("out."));
                if (!in && !out) continue;
                sum[out] += it.value().toLongLong();
                if (!it.key().endsWith(QLatin1String(".quic"))) kinds[out] += it.value().toLongLong();
            }
            QCOMPARE(m.value("wire.in").toLongLong(), x->in);
            QCOMPARE(m.value("wire.out").toLongLong(), x->out);
            QCOMPARE(sum[0], x->in);
            QCOMPARE(sum[1], x->out);
            const qint64 gapIn = x->in - kinds[0], gapOut = x->out - kinds[1];
            qInfo("%s: in %lld, kinds %lld, quic %lld (%.1f %%); out %lld, kinds %lld, quic %lld (%.1f %%); handshake %lld/%lld; streams %lld/%lld "
                  "in %lld/%lld datagrams", x == &l ? "leaf" : "router",
                  x->in, kinds[0], gapIn, 100.0 * double(gapIn) / double(x->in), x->out, kinds[1], gapOut, 100.0 * double(gapOut) / double(x->out),
                  m.value("in.handshake").toLongLong(), m.value("out.handshake").toLongLong(), m.value("streams.in").toLongLong(),
                  m.value("streams.out").toLongLong(), m.value("datagrams.in.quic").toLongLong(), m.value("datagrams.out.quic").toLongLong());
            // QUIC's share of the datagrams of established connections, per datagram: the 1-RTT header and the 16-byte
            // tag, the stream frame's header, 4.5's mask and the random padding of a small one, ACK frames and the
            // connection's own frames (HANDSHAKE_DONE, NEW_CONNECTION_ID, CONNECTION_CLOSE). Measured: about 40 bytes a
            // full datagram of a transfer, 65 to 80 on these small exchanges; bounded here by 16 and 128
            const qint64 dgrams[2] = {m.value("datagrams.in.quic").toLongLong(), m.value("datagrams.out.quic").toLongLong()};
            for (int d = 0; d < 2; ++d) {
                const qint64 gap = d ? gapOut : gapIn;
                QVERIFY2(gap >= 16 * dgrams[d] && gap <= 128 * dgrams[d],
                         qPrintable(QStringLiteral("%1 bytes over %2 datagrams").arg(QString::number(gap), QString::number(dgrams[d]))));
            }
        }
    }

    // two users and an index node: one shares a file, the other searches, finds the source and downloads. After the
    // core's traffic line each writes its two lines; their kinds add up to their totals, both totals together are the
    // traffic line's ed3k part, and no node ID, address or name stands in them
    void linesWithTheTrafficLine()
    {
        CoreRateLimiter lim(nullptr);
        CoreBandwidth bw(&lim, nullptr);
        bw.start();                                                // counts from here, as the program's start
        IndexNode index;
        User a, b;
        a.limiter = b.limiter = &lim;
        a.make();
        b.make();
        bw.setAfterTrafficLine([&] {
            a.p->logTrafficKinds();
            b.p->logTrafficKinds();
        });
        const QByteArray content = randomBytes(2 * int(kBlock) + 4321);
        const SharedFile f = a.lib.add("Quorvan.Zibble.test.mkv", content);
        a.p->setSharedFiles({f});
        a.p->start();
        b.p->start();
        a.p->addServer(nodeLink(index.contact), {});
        b.p->addServer(nodeLink(index.contact), {});
        QTRY_COMPARE_WITH_TIMEOUT(index.n->kad()->records()->sources(), 1, 30000);
        const auto under = [&](const char *w) {
            KadAnswerMsg x;
            index.n->kad()->records()->findFiles(keywordTarget(w), {}, &x, QDateTime::currentSecsSinceEpoch());
            return int(x.files.size());
        };
        QTRY_COMPARE_WITH_TIMEOUT(under("zibble"), 1, 30000);   // keywords go out one by one: both words of the search
        QTRY_COMPARE_WITH_TIMEOUT(under("quorvan"), 1, 30000);
        QTRY_COMPARE_WITH_TIMEOUT(b.p->status().state, ConnState::Connected, 10000);
        QSignalSpy hits(b.p.get(), &NetworkPlugin::searchHits), done(b.p.get(), &NetworkPlugin::searchDone);
        SearchQuery q;
        q.id = 3;
        q.text = "zibble quorvan";
        b.p->search(q);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 10000);
        QCOMPARE(hits.size(), 1);
        const SearchHit h = hits[0][1].value<QList<SearchHit>>().value(0);
        QSignalSpy found(b.p.get(), &NetworkPlugin::sourcesFound);
        b.p->findSources("d1", h.hashes, h.size, h.fileName);
        QTRY_COMPARE_WITH_TIMEOUT(found.size(), 1, 10000);
        Fetch g(b.p->openSource("d1", h.hashes, h.size, found[0][1].value<QList<SearchSource>>().value(0)), h.size, 100000);
        QTRY_VERIFY2_WITH_TIMEOUT(g.done == h.size || !g.error.isEmpty(), qPrintable(g.s->stateText()), 20000);
        QVERIFY(g.got == content);

        // the search went to the index node (the index link), the file's data and its control are apart
        const QVariantMap bm = b.p->debugInfo(), am = a.p->debugInfo();
        QVERIFY(bm.value("started").toBool());
        QVERIFY(bm.value("asking.index").toLongLong() >= 2);       // the keyword search and the source lookup at least
        QVERIFY2(bm.value("in.filedata").toLongLong() == content.size(), qPrintable(bm.value("in.filedata").toString()));
        QVERIFY2(am.value("out.filedata").toLongLong() >= content.size(), qPrintable(am.value("out.filedata").toString()));
        QVERIFY(bm.value("out.filectl").toLongLong() > 0 && am.value("in.filectl").toLongLong() > 0);
        QVERIFY(am.value("asked.filectl").toLongLong() >= 1);
        QVERIFY(am.value("own.sourcesOut").toLongLong() >= 1 && am.value("own.storeLookups").toLongLong() >= 2);

        // the lines, once the plugins gave the limiter every byte (each second); tried again while something still moves
        listen();
        bool matched = false;
        QString why;
        QStringList shown;
        for (int tries = 0; tries < 6 && !matched; ++tries) {
            QTest::qWait(1500);
            captured().clear();
            for (int i = 0; i < 600; ++i) bw.tickNow();               // the 600th writes the traffic line
            const QStringList lines = ed3kLines();
            QString traffic;
            for (const QString &l : captured())
                if (l.contains(QLatin1String("traffic since the start"))) traffic = l;
            if (lines.size() != 4 || traffic.isEmpty()) {
                why = QStringLiteral("lines: ") + captured().join(QLatin1Char('\n'));
                continue;
            }
            QVERIFY(lines[0].contains(QLatin1String("ed3k traffic by kind")) && lines[1].contains(QLatin1String("ed3k counts")));
            QVERIFY(lines[2].contains(QLatin1String("ed3k traffic by kind")) && lines[3].contains(QLatin1String("ed3k counts")));
            QVERIFY(captured().indexOf(traffic) < captured().indexOf(lines[0]));   // after the traffic line
            qint64 totalIn = 0, totalOut = 0;
            for (int i : {0, 2}) {
                qint64 allIn = -1, allOut = -1, sumIn = 0, sumOut = 0;
                const QList<LinePart> parts = lineParts(lines[i], &allIn, &allOut);
                QVERIFY2(parts.size() >= 4, qPrintable(lines[i]));
                for (const LinePart &p : parts) {
                    sumIn += p.in;
                    sumOut += p.out;
                }
                QCOMPARE(sumIn, allIn);
                QCOMPARE(sumOut, allOut);
                // QUIC's own: at most 128 bytes a datagram (see kindsOnBothSides)
                static const QRegularExpression dg(QStringLiteral("; datagrams (\\d+)/(\\d+); all "));
                const auto dm = dg.match(lines[i]);
                QVERIFY2(dm.hasMatch(), qPrintable(lines[i]));
                for (const LinePart &p : parts)
                    if (p.name == QLatin1String("quic"))
                        QVERIFY2(p.in <= 128 * dm.captured(1).toLongLong() && p.out <= 128 * dm.captured(2).toLongLong(), qPrintable(lines[i]));
                totalIn += allIn;
                totalOut += allOut;
            }
            QVERIFY(lines[2].contains(QLatin1String(" index ")) && lines[2].contains(QLatin1String(" filedata ")));
            static const QRegularExpression ed3k(QStringLiteral("all in: .*\\bed3k (\\d+).*; all out: .*\\bed3k (\\d+)"));
            const auto m = ed3k.match(traffic);
            QVERIFY2(m.hasMatch(), qPrintable(traffic));
            if (m.captured(1).toLongLong() == totalIn && m.captured(2).toLongLong() == totalOut) matched = true;
            else why = QStringLiteral("%1 / ed3k lines %2/%3").arg(traffic, QString::number(totalIn), QString::number(totalOut));
            // no node ID, address, port or name of the test in the lines
            for (const QString &l : lines) {
                for (const QByteArray &id : {a.p->node()->id(), b.p->node()->id(), index.n->id()}) {
                    QVERIFY(!l.contains(QString::fromLatin1(id.toHex())));
                    QVERIFY(!l.contains(QString::fromLatin1(id.toHex().left(8))));
                }
                QVERIFY(!l.contains(QLatin1String("127.0.0.1")) && !l.contains(QLatin1String("Quorvan"), Qt::CaseInsensitive)
                        && !l.contains(QLatin1String("zibble"), Qt::CaseInsensitive));
            }
            shown = lines;
        }
        hear();
        for (const QString &l : std::as_const(shown)) qInfo("%s", qUtf8Printable(l));
        QVERIFY2(matched, qPrintable(why));
        bw.shutdown();
    }

    // ed3k off: never started, or stopped after it counted, writes nothing after the traffic line; started but quiet
    // (nothing counted yet) neither
    void nothingWhileOff()
    {
        CoreRateLimiter lim(nullptr);
        CoreBandwidth bw(&lim, nullptr);
        bw.start();
        User off, on;
        bw.setAfterTrafficLine([&] {
            off.p->logTrafficKinds();
            on.p->logTrafficKinds();
        });
        listen();
        captured().clear();
        for (int i = 0; i < 600; ++i) bw.tickNow();
        QVERIFY2(ed3kLines().isEmpty(), qPrintable(ed3kLines().join(QLatin1Char('\n'))));
        QVERIFY(!off.p->debugInfo().value("started").toBool());
        // started, no node known yet: nothing counted, no line
        on.p->start();
        QVERIFY(on.p->debugInfo().value("started").toBool());
        if (on.p->debugInfo().value("wire.out").toLongLong() == 0) {
            captured().clear();
            for (int i = 0; i < 600; ++i) bw.tickNow();
            QVERIFY2(ed3kLines().isEmpty(), qPrintable(ed3kLines().join(QLatin1Char('\n'))));
        }
        // a node of its own to talk to, so something is counted; then stopped
        IndexNode index;
        on.p->addServer(nodeLink(index.contact), {});
        QTRY_COMPARE_WITH_TIMEOUT(on.p->status().state, ConnState::Connected, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(on.p->debugInfo().value("wire.out").toLongLong() > 0, 5000);
        captured().clear();
        for (int i = 0; i < 600; ++i) bw.tickNow();
        QCOMPARE(ed3kLines().size(), 2);                           // on: its two lines, the other none
        on.p->stop();
        QVERIFY(on.p->debugInfo().value("wire.out").toLongLong() > 0);   // the counts stay, the lines do not come
        captured().clear();
        for (int i = 0; i < 600; ++i) bw.tickNow();
        QVERIFY2(ed3kLines().isEmpty(), qPrintable(ed3kLines().join(QLatin1Char('\n'))));
        hear();
        bw.shutdown();
    }
};

QTEST_GUILESS_MAIN(TstEd3kCount)
#include "tst_ed3k_count.moc"
