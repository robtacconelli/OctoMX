// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k: waiting in an uploader's queue and choosing sources (Protocol.md 12.3 to 12.5), against uploaders
// written here frame by frame, and against OctoMX's own uploader. Only generated data, on this computer.
#include "ed3k_test_util.h"
#include "ed3k_tree.h"
#include "mxhash/blake3.h"

namespace {

// One zstd frame of the 5.3 profile (no magic number) of RLE blocks: `n` times the byte `c`
QByteArray rleFrame(char c, qint64 n, bool dictionary = false)
{
    QByteArray f;
    f += char(dictionary ? 0xA1 : 0xA0);               // single segment, 4 bytes of content size, maybe a dictionary ID
    if (dictionary) f += char(7);
    for (int i = 0; i < 4; ++i) f += char(n >> (8 * i));
    for (qint64 at = 0; at < n;) {
        const qint64 k = qMin<qint64>(128 * 1024, n - at);
        at += k;
        const quint32 h = (at == n ? 1 : 0) | 1 << 1 | quint32(k) << 3;
        f += char(h);
        f += char(h >> 8);
        f += char(h >> 16);
        f += c;
    }
    return f;
}

// An uploader that answers as a test tells it: queues, sends away, offers slots, holds blocks back.
struct FakeUp {
    std::unique_ptr<Node> n;
    QByteArray content, root;
    HashTree tree;
    int corrupt = -1;                                  // this block goes out damaged
    bool compress = false;                             // blocks of one repeated byte go out as zstd (12.3)
    int wrongPlain = -1, dictionary = -1;              // this block's frame decodes to another length / names a dictionary
    QList<bool> raws;                                  // BlockRequest.raw of every request
    bool hold = false;                                 // blocks wait for release()
    QList<std::function<void()>> held;
    // the answer to the first FileRequest of a stream; unset: a slot
    std::function<void(Exchange *x, const FileRequestMsg &m)> first;
    QList<FileRequestMsg> requests;                    // every FileRequest, of every stream
    QList<qint64> requestAt;
    QList<QPointer<Exchange>> streams;
    QList<int> errors;                                 // codes of Error frames received
    QPointer<QuicConn> conn;
    int hashRequests = 0;
    int hashMode = 0;                                  // HashRequest: 0 answered, 1 never answered, 2 NOT_FOUND
    QTimer pinger;                                     // FileStatus now and then, while blocks are held back
    explicit FakeUp(const QByteArray &data) : content(data)
    {
        Node::Options o;
        o.network = kNet;
        o.agent = "fake uploader";
        n = std::make_unique<Node>(Identity::generate(), o);
        auto *s = new QUdpSocket;
        if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
        n->start(s);
        QByteArray values;
        for (qint64 i = 0; i < blockCount(data.size()); ++i)
            values += mx::hash::Blake3::subtreeCv(QByteArrayView(data).sliced(i * kBlock, blockLength(data.size(), i)), quint64(i * (kBlock / 1024)));
        tree = HashTree(values);
        root = mx::hash::Blake3::hash(data);
        n->onFileRequest = [this](Exchange *x, QuicConn *c, const QByteArray &body) {
            conn = c;
            streams << x;
            FileRequestMsg m;
            m.parse(body);
            seen(m);
            serve(x);
            if (first) first(x, m);
            else grant(x, true);
        };
    }
    void seen(const FileRequestMsg &m)
    {
        requests << m;
        requestAt << Node::now();
    }
    PeerAddr addr() const
    {
        PeerAddr a;
        a.id = n->id();
        a.ep = n->adopted();
        return a;
    }
    SearchSource source() const
    {
        SearchSource s;
        s.net = Net::Ed3k;
        s.uri = peerUri(addr());
        return s;
    }
    void status(Exchange *x, bool full, quint32 rank, quint32 recheck)
    {
        FileStatusMsg s;
        if (full) {
            s.size = quint64(content.size());
            s.have = QByteArray();
            s.name = "debian-test.iso";
        }
        s.rank = rank;
        s.recheck = recheck;
        x->send(Msg::FileStatus, s.encode());
    }
    void grant(Exchange *x, bool full) { status(x, full, 0, 0); }
    void sendBlock(const QPointer<Exchange> &x, qint64 b)
    {
        if (!x || !x->stream()) return;
        QByteArray d = content.mid(b * kBlock, blockLength(content.size(), b));
        if (b == corrupt) d[7] = char(d[7] ^ 1);
        BlockMsg m;
        m.offset = quint64(b * kBlock);
        if (compress) {
            m.plain = quint32(d.size());
            if (b == wrongPlain) d.chop(1);
            d = rleFrame(d[0], d.size(), b == dictionary);
        }
        m.size = quint32(d.size());
        x->send(Msg::Block, m.encode());
        x->stream()->write(d);
    }
    void release()
    {
        const auto h = held;
        held.clear();
        for (const auto &f : h) f();
    }
    // the frames after the first FileRequest; `answerFirst`: a stream opened here, the first FileRequest is answered
    void serve(Exchange *x, bool answerFirst = false)
    {
        const QPointer<Exchange> px(x);
        auto pending = std::make_shared<bool>(answerFirst);
        QObject::connect(x->stream(), &QuicStream::readyRead, x, [this, px, pending] {
            if (!px || !px->stream()) return;
            px->reader.feed(px->stream()->readAll());
            int type = 0;
            QByteArray body;
            while (px && px->reader.next(&type, &body) == FrameReader::Frame) {
                if (type == int(Msg::FileRequest)) {
                    FileRequestMsg m;
                    m.parse(body);
                    seen(m);
                    if (*pending) {
                        *pending = false;
                        grant(px, true);
                    }
                } else if (type == int(Msg::BlockRequest)) {
                    BlockRequestMsg m;
                    m.parse(body);
                    raws << m.raw;
                    for (quint64 off : std::as_const(m.offset)) {
                        const qint64 b = qint64(off) / kBlock;
                        if (hold) held << [this, px, b] { sendBlock(px, b); };
                        else sendBlock(px, b);
                    }
                } else if (type == int(Msg::HashRequest)) {
                    HashRequestMsg m;
                    m.parse(body);
                    ++hashRequests;
                    if (hashMode == 1) continue;
                    if (hashMode == 2) {
                        ErrorMsg e;
                        e.code = Err::NotFound;
                        px->send(Msg::Error, e.encode());       // does not close the stream
                        continue;
                    }
                    HashAnswerMsg a;
                    a.cvs = tree.values(qint64(m.first), m.count);
                    a.proof = tree.proof(qint64(m.first), m.count);
                    px->send(Msg::HashAnswer, a.encode());
                } else if (type == int(Msg::Error)) {
                    ErrorMsg e;
                    e.parse(body);
                    errors << int(e.code);
                }
            }
        });
    }
    // 12.5: a free slot for the downloader at the other end of `conn`
    Exchange *offer()
    {
        QuicStream *q = conn ? conn->openStream() : nullptr;
        if (!q) return nullptr;
        auto *x = new Exchange(q, q);
        PbWriter w;
        w.bytes(1, root);
        x->send(Msg::SlotOffer, w.out);
        streams << x;
        serve(x, true);
        return x;
    }
};

// fetches a file the way the engine does, from one source; requests one block after the other
struct Client {
    std::unique_ptr<RangeSource> s;
    QByteArray got;
    qint64 done = 0;
    QStringList errors;
    QList<RangeSource::State> states;
    explicit Client(RangeSource *src, qint64 size) : s(src), got(size, 0)
    {
        QObject::connect(src, &RangeSource::stateChanged, src, [this] { states << s->state(); });
        QObject::connect(src, &RangeSource::data, src, [this](qint64 off, const QByteArray &b) { got.replace(off, b.size(), b); });
        QObject::connect(src, &RangeSource::requestFinished, src, [this](qint64, qint64 len, bool ok, const QString &e) {
            if (ok) done += len;
            else errors << e;
        });
    }
    bool ready() const { return s->state() == RangeSource::Ready || s->state() == RangeSource::Busy; }
};

// a user's speed limits, nothing else
struct Limits : RateLimiter {
    int up = 0, down = 0;
    qint64 acquiredDown = 0, fileDown = 0;           // tokens taken for download, file bytes that came
    qint64 acquire(Dir d, qint64 bytes) override
    {
        if (d == Down) acquiredDown += bytes;
        return bytes;
    }
    void account(Dir, Net, qint64) override {}
    void accountTraffic(Dir d, Net, qint64, qint64 payload) override
    {
        if (d == Down) fileDown += payload;
    }
    int limitBps(Dir d) const override { return d == Up ? up : down; }
};

} // namespace

class TstEd3kQueue : public QObject {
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
    static FileHashes hashesOf(const QByteArray &root)
    {
        FileHashes h;
        h.blake3 = root;
        return h;
    }
private slots:
    void cleanup()
    {
        Node::setSecondForTests(1000);
        SourceHub::s_clockShift = 0;
    }

    // Bug 1: sent away with `recheck`, the downloader waits in the queue and comes back then, with `brief`
    void comesBackAtRecheck()
    {
        Node::setSecondForTests(2);                    // 1,800 s are 3.6 s here
        FakeUp up(randomBytes(3 * int(kBlock)));
        int streams = 0;
        up.first = [&](Exchange *x, const FileRequestMsg &) {
            if (++streams == 1) {
                up.status(x, true, 5, 600);            // below 1,800: read as 1,800
                x->stream()->finish();
            } else {
                up.grant(x, true);
            }
        };
        User b;
        b.p->start();
        Client c(b.p->openSource("d", hashesOf(up.root), up.content.size(), up.source()), up.content.size());
        c.s->open();
        QTRY_COMPARE_WITH_TIMEOUT(c.s->stateText(), QString("Remotely Queued (5)"), 10000);
        QCOMPARE(c.s->descriptor().extra.value("queueRank").toInt(), 5);
        QTest::qWait(500);                             // the uploader closed the stream: still queued
        QCOMPARE(c.s->state(), RangeSource::Queued);
        QVERIFY(!c.states.contains(RangeSource::Failed));
        const qint64 wait = static_cast<Ed3kSource *>(c.s.get())->comeBackIn();
        QVERIFY2(wait > 2000 && wait <= 3600, qPrintable(QString::number(wait)));
        QCOMPARE(up.requests.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 15000);
        QCOMPARE(up.requests.size(), 2);
        QVERIFY(up.requestAt[1] - up.requestAt[0] >= 3400);
        QVERIFY(up.requests[1].brief);                 // name and size are known
        QCOMPARE(up.requests[1].root, up.root);
    }

    // Bug 1: BUSY with `retry_after`: not sooner than it says, and waiting meanwhile
    void busyRetryAfter()
    {
        Node::setSecondForTests(10);
        FakeUp up(randomBytes(2 * int(kBlock)));
        up.first = [&](Exchange *x, const FileRequestMsg &) {
            if (up.requests.size() == 1) x->error(Err::Busy, 150);   // 1.5 s here
            else up.grant(x, true);
        };
        User b;
        b.p->start();
        Client c(b.p->openSource("d", hashesOf(up.root), up.content.size(), up.source()), up.content.size());
        c.s->open();
        QTRY_COMPARE_WITH_TIMEOUT(up.requests.size(), 1, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(c.s->state(), RangeSource::Queued, 5000);
        QTest::qWait(700);
        QCOMPARE(c.s->state(), RangeSource::Queued);
        QCOMPARE(up.requests.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 10000);
        QVERIFY(up.requestAt[1] - up.requestAt[0] >= 1400);
        QVERIFY(!c.states.contains(RangeSource::Failed));
    }

    // Bug 1: a SlotOffer is taken by the download that waits there; one from a node we are not queued at is DENIED
    void slotOffer()
    {
        Node::setSecondForTests(1000);                 // no come-back during the test
        FakeUp up(randomBytes(2 * int(kBlock)));
        up.first = [&](Exchange *x, const FileRequestMsg &) {
            up.status(x, true, 3, 3600);
            x->stream()->finish();
        };
        User b;
        b.p->start();
        Client c(b.p->openSource("d", hashesOf(up.root), up.content.size(), up.source()), up.content.size());
        c.s->open();
        QTRY_COMPARE_WITH_TIMEOUT(c.s->stateText(), QString("Remotely Queued (3)"), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(up.conn && up.conn->isReady(), 5000);
        QPointer<Exchange> x = up.offer();
        QVERIFY(x);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 10000);
        QCOMPARE(up.requests.size(), 2);
        QCOMPARE(up.requests[1].root, up.root);
        QVERIFY(up.errors.isEmpty());
        c.s->request(0, kBlock);                       // the slot works on the offer's exchange
        QTRY_COMPARE_WITH_TIMEOUT(c.done, kBlock, 10000);
        QVERIFY(c.got.left(kBlock) == up.content.left(kBlock));

        // an uploader nobody waits at
        FakeUp other(randomBytes(int(kBlock)));
        QPointer<QuicConn> oc;
        other.n->reach(PeerAddr{b.p->node()->id(), b.p->node()->adopted(), {}}, [&](QuicConn *k) { oc = k; });
        QTRY_VERIFY_WITH_TIMEOUT(oc && oc->isReady(), 10000);
        other.conn = oc;
        QVERIFY(other.offer());
        QTRY_COMPARE_WITH_TIMEOUT(other.errors.size(), 1, 10000);
        QCOMPARE(other.errors[0], int(Err::Denied));
        // queued there once, but the download has gone: NOT_FOUND, and the entry is removed
        c.s->close();
        c.s.reset();
        QVERIFY(up.offer());
        QTRY_COMPARE_WITH_TIMEOUT(up.errors.size(), 1, 10000);
        QCOMPARE(up.errors[0], int(Err::NotFound));
    }

    // Bug 6: two downloads at one uploader share one file stream; the second waits for its turn
    void oneStreamPerUploader()
    {
        User a, b;
        const QByteArray one = randomBytes(2 * int(kBlock)), two = randomBytes(3 * int(kBlock));
        a.p->setSharedFiles({a.lib.add("debian-one.iso", one), a.lib.add("debian-two.iso", two)});
        a.p->start();
        b.p->start();
        const QByteArray r1 = mx::hash::Blake3::hash(one), r2 = mx::hash::Blake3::hash(two);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + r1.toHex()))
                                 && QFile::exists(a.dir.filePath("ed3k/trees/" + r2.toHex())), 10000);
        Client c1(b.p->openSource("d1", hashesOf(r1), one.size(), sourceOf(a)), one.size());
        Client c2(b.p->openSource("d2", hashesOf(r2), two.size(), sourceOf(a)), two.size());
        c1.s->open();
        c2.s->open();
        QTRY_VERIFY_WITH_TIMEOUT(c1.ready(), 10000);
        QCOMPARE(c2.s->state(), RangeSource::Connecting);     // no remote queue: Auto Enter Queue does not close it
        QVERIFY(c2.s->stateText().startsWith("Waiting"));
        QCOMPARE(c2.s->descriptor().extra.value("queueRank").toInt(), 0);   // no position: Auto Enter Queue leaves it
        c1.s->request(0, one.size());
        QTRY_COMPARE_WITH_TIMEOUT(c1.done, one.size(), 10000);
        QVERIFY(c1.got == one);
        QTest::qWait(300);
        QVERIFY(c1.ready());                           // never replaced by the other download's stream
        QVERIFY(!c1.states.contains(RangeSource::Failed));
        c1.s->close();                                 // the first download is complete: the turn goes on
        QTRY_VERIFY_WITH_TIMEOUT(c2.ready(), 10000);
        c2.s->request(0, two.size());
        QTRY_COMPARE_WITH_TIMEOUT(c2.done, two.size(), 10000);
        QVERIFY(c2.got == two);
    }

    // review of 7a1cfb8, 1: two downloads queued at one uploader do not swap the stream; only a slot with nothing
    // asked goes to a download that waits for it. 5: an offer while the turn is handed on is the next one's.
    void queuedDownloadsKeepTheirStream()
    {
        Node::setSecondForTests(100);                  // 5 s are 0.5 s
        FakeUp up(randomBytes(2 * int(kBlock)));
        up.first = [&](Exchange *x, const FileRequestMsg &) { up.status(x, true, 3, 0); };   // queued, stays connected
        User b;
        b.p->start();
        Client c1(b.p->openSource("d1", hashesOf(up.root), up.content.size(), up.source()), up.content.size());
        Client c2(b.p->openSource("d2", hashesOf(randomBytes(32)), up.content.size(), up.source()), up.content.size());
        c1.s->open();
        c2.s->open();
        QTRY_COMPARE_WITH_TIMEOUT(c1.s->stateText(), QString("Remotely Queued (3)"), 10000);
        QCOMPARE(c2.s->state(), RangeSource::Connecting);
        QTest::qWait(3000);
        QCOMPARE(up.requests.size(), 1);               // never given away while queued
        QCOMPARE(c1.s->stateText(), QString("Remotely Queued (3)"));
        QVERIFY(c2.s->stateText().startsWith("Waiting"));
        // the first download ends; before the second hears of its turn, the uploader's offer comes: it takes it
        auto *s2 = static_cast<Ed3kSource *>(c2.s.get());
        QuicConn *conn = b.p->node()->connectionTo(up.n->id());
        QVERIFY(conn);
        c1.s->close();
        QuicStream *q = conn->openStream();            // stands for the offer's exchange
        auto *x = new Exchange(q, q);
        PbWriter w;
        w.bytes(1, up.root);
        b.p->hub()->slotOffer(x, conn, w.out);
        QVERIFY(s2->hasStream());
        QTRY_COMPARE_WITH_TIMEOUT(up.requests.size(), 2, 5000);
    }

    // review of 7a1cfb8, 2: queued, a lost connection is no failure: back later; an offer for a file a download
    // still wants is taken also when the engine let its source go
    void offerAfterTheSourceWentAway()
    {
        Node::setSecondForTests(1000);
        FakeUp up(randomBytes(2 * int(kBlock)));
        up.first = [&](Exchange *x, const FileRequestMsg &) { up.status(x, true, 2, 0); };
        User b;
        b.p->start();
        const FileHashes h = hashesOf(up.root);
        auto c = std::make_unique<Client>(b.p->openSource("d", h, up.content.size(), up.source()), up.content.size());
        c->s->open();
        QTRY_COMPARE_WITH_TIMEOUT(c->s->stateText(), QString("Remotely Queued (2)"), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(up.conn && up.conn->isReady(), 5000);
        up.conn->close(CloseNormal);
        QTRY_VERIFY_WITH_TIMEOUT(static_cast<Ed3kSource *>(c->s.get())->comeBackIn() > 0, 5000);
        QCOMPARE(c->s->state(), RangeSource::Queued);
        QVERIFY(!c->states.contains(RangeSource::Failed));
        // the engine lets the source go; the download still wants the file
        c.reset();
        b.p->findSources("d", h, up.content.size(), "debian-test.iso");
        // the engine opens a source when it is told of one, at once (Download::addSources), or never
        QSignalSpy found(b.p.get(), &NetworkPlugin::sourcesFound);
        bool engineOpens = false;
        std::unique_ptr<Client> again;
        connect(b.p.get(), &NetworkPlugin::sourcesFound, this, [&](const QString &id, const QList<SearchSource> &l) {
            if (!engineOpens || l.size() != 1) return;
            again = std::make_unique<Client>(b.p->openSource(id, h, up.content.size(), l[0]), up.content.size());
            again->s->open();
        });
        QPointer<QuicConn> oc;
        up.n->reach(PeerAddr{b.p->node()->id(), b.p->node()->adopted(), {}}, [&](QuicConn *k) { oc = k; });
        QTRY_VERIFY_WITH_TIMEOUT(oc && oc->isReady(), 10000);
        up.conn = oc;
        // review of fdcbe51, 5: the engine does not open it (paused, at its source limit...): NOT_FOUND at once,
        // not an offer left open for 20 s
        QElapsedTimer t;
        t.start();
        QVERIFY(up.offer());
        QTRY_COMPARE_WITH_TIMEOUT(up.errors, QList<int>({int(Err::NotFound)}), 5000);
        QVERIFY(t.elapsed() < 3000);
        QCOMPARE(found.size(), 1);
        QCOMPARE(found[0][0].toString(), QString("d"));
        QCOMPARE(found[0][1].value<QList<SearchSource>>().size(), 1);
        // it opens one: the offer is taken on its exchange
        up.errors.clear();
        engineOpens = true;
        QVERIFY(up.offer());
        QTRY_VERIFY_WITH_TIMEOUT(again && again->ready(), 10000);
        QVERIFY(up.errors.isEmpty());
        QCOMPARE(up.requests.last().root, up.root);
    }

    // review of fdcbe51, 4: a download that gave the uploader away with nothing to ask gets it back later
    // (the engine can give it ranges only once it holds the uploader), from a holder that has nothing to ask
    void yieldedDownloadGetsTheTurnBack()
    {
        Node::setSecondForTests(100);                  // 5 s are 0.5 s, 30 s are 3 s
        User a, b;
        const QByteArray one = randomBytes(2 * int(kBlock)), two = randomBytes(2 * int(kBlock));
        a.p->setSharedFiles({a.lib.add("debian-one.iso", one), a.lib.add("debian-two.iso", two)});
        a.p->start();
        b.p->start();
        const QByteArray r1 = mx::hash::Blake3::hash(one), r2 = mx::hash::Blake3::hash(two);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + r1.toHex()))
                                 && QFile::exists(a.dir.filePath("ed3k/trees/" + r2.toHex())), 10000);
        Client c1(b.p->openSource("d1", hashesOf(r1), one.size(), sourceOf(a)), one.size());
        Client c2(b.p->openSource("d2", hashesOf(r2), two.size(), sourceOf(a)), two.size());
        c1.s->open();
        c2.s->open();
        QTRY_VERIFY_WITH_TIMEOUT(c1.ready(), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(c2.ready(), 10000);   // the first had nothing to ask: it gave the uploader away
        QVERIFY(!c1.ready());
        // the second asks nothing either; the first wants the uploader again and gets it back
        QTRY_VERIFY_WITH_TIMEOUT(c1.ready(), 15000);
        c1.s->request(0, one.size());
        QTRY_COMPARE_WITH_TIMEOUT(c1.done, one.size(), 10000);
        QVERIFY(c1.got == one);
        Node::setSecondForTests(1000);
    }

    // Bug 2: not used for 4 h after wrong data, also when the engine let the source go and after a restart
    void avoidedSourceIsRemembered()
    {
        User a, b;
        const QByteArray content = randomBytes(4 * int(kBlock));
        a.p->setSharedFiles({a.lib.add("ubuntu-test.iso", content)});
        a.p->start();
        b.p->start();
        const FileHashes h = hashesOf(mx::hash::Blake3::hash(content));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 10000);
        a.lib.damaged = true;                          // block 2 goes out damaged
        {
            Client c(b.p->openSource("d", h, content.size(), sourceOf(a)), content.size());
            c.s->open();
            QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 10000);
            c.s->request(0, content.size());
            QTRY_COMPARE_WITH_TIMEOUT(c.s->state(), RangeSource::Failed, 20000);
            QCOMPARE(c.s->stateText(), QString("Sent wrong data"));
        }
        QTest::qWait(1500);                            // the plugin forgets the values of a file nobody fetches
        const auto opened = [&]() -> QString {
            std::unique_ptr<RangeSource> s(b.p->openSource("d", h, content.size(), sourceOf(a)));
            s->open();
            for (int i = 0; i < 100 && s->state() != RangeSource::Failed; ++i) QTest::qWait(50);
            return s->stateText();
        };
        QCOMPARE(opened(), QString("Not used: it sent wrong data"));
        QVERIFY(!b.p->node()->banned(a.p->node()->id()));     // one bad block is no ban
        b.make();
        b.p->start();
        QCOMPARE(opened(), QString("Not used: it sent wrong data"));
        // told about the block, the uploader found its copy damaged and stopped sharing it; repaired, shared again
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 5000);
        a.lib.damaged = false;
        a.p->setSharedFiles({a.lib.add("ubuntu-test.iso", content)});
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 10000);
        SourceHub::s_clockShift = 4 * 3600 + 10;       // 4 h later it is a source again
        b.make();
        b.p->start();
        std::unique_ptr<RangeSource> s(b.p->openSource("d", h, content.size(), sourceOf(a)));
        s->open();
        QTRY_VERIFY_WITH_TIMEOUT(s->state() == RangeSource::Ready, 10000);
    }

    // Bug 3: a bad block before any block passed drops the values; honest blocks on their way are not blamed,
    // the sender and the source of the values are not used for 4 h
    void badFirstBlockSparesHonestSources()
    {
        const QByteArray content = randomBytes(8 * int(kBlock));
        FakeUp values(content), liar(content), honest(content);
        values.hold = liar.hold = honest.hold = true;
        liar.corrupt = 2;
        User b;
        b.p->start();
        const FileHashes h = hashesOf(values.root);
        Client cv(b.p->openSource("d", h, content.size(), values.source()), content.size());
        Client cl(b.p->openSource("d", h, content.size(), liar.source()), content.size());
        Client ch(b.p->openSource("d", h, content.size(), honest.source()), content.size());
        for (Client *c : {&cv, &cl, &ch}) c->s->open();
        QTRY_VERIFY_WITH_TIMEOUT(cv.ready() && cl.ready() && ch.ready(), 10000);
        cv.s->request(7 * kBlock, kBlock);             // the values come from here; its block is held back
        QTRY_COMPARE_WITH_TIMEOUT(values.hashRequests, 1, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(values.held.size(), 1, 10000);
        cl.s->request(2 * kBlock, kBlock);
        ch.s->request(5 * kBlock, kBlock);
        QTRY_VERIFY_WITH_TIMEOUT(liar.held.size() == 1 && honest.held.size() == 1, 10000);
        QCOMPARE(liar.hashRequests + honest.hashRequests, 0);   // the values were there
        liar.release();                                // the bad block: the size may be false
        QTRY_COMPARE_WITH_TIMEOUT(cl.s->state(), RangeSource::Failed, 10000);
        QVERIFY(b.p->hub()->avoided(values.root, liar.n->id()));
        QVERIFY(b.p->hub()->avoided(values.root, values.n->id()));
        QVERIFY(!b.p->hub()->avoided(values.root, honest.n->id()));
        QVERIFY(!b.p->node()->banned(liar.n->id()));
        honest.hold = false;
        honest.release();                              // checked once its values are there again
        QTRY_COMPARE_WITH_TIMEOUT(ch.done, kBlock, 10000);
        QVERIFY(ch.got.mid(5 * kBlock, kBlock) == content.mid(5 * kBlock, kBlock));
        QCOMPARE(honest.hashRequests, 1);
        QVERIFY(ch.errors.isEmpty());
        QVERIFY(ch.ready());
        values.release();                              // the source of the false values is not used
        QTRY_COMPARE_WITH_TIMEOUT(cv.s->state(), RangeSource::Failed, 10000);
        QVERIFY(cv.got.mid(7 * kBlock, kBlock) == QByteArray(kBlock, 0));
    }

    // 12.3: a block may come compressed; one of the wrong length or with a dictionary is a protocol fault
    void compressedBlocks()
    {
        QByteArray content;
        for (char c : {'a', 'b', 'c', 'd'}) content += QByteArray(int(kBlock), c);
        content += QByteArray(1000, 'e');
        FakeUp up(content);
        up.compress = true;
        User b;
        b.p->start();
        const FileHashes h = hashesOf(up.root);
        {
            Client c(b.p->openSource("d", h, content.size(), up.source()), content.size());
            c.s->open();
            QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 10000);
            c.s->request(0, content.size());
            QTRY_COMPARE_WITH_TIMEOUT(c.done, qint64(content.size()), 10000);
            QVERIFY(c.got == content);
            QVERIFY(!up.raws.isEmpty() && !up.raws.contains(true));   // compression is not refused
        }
        for (int bad : {0, 1}) {
            FakeUp liar(content);
            liar.compress = true;
            (bad ? liar.dictionary : liar.wrongPlain) = 2;
            Client c(b.p->openSource("d", h, content.size(), liar.source()), content.size());
            c.s->open();
            QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 10000);
            c.s->request(2 * kBlock, kBlock);
            QTRY_COMPARE_WITH_TIMEOUT(c.s->state(), RangeSource::Failed, 10000);
            QCOMPARE(c.s->stateText(), QString("Protocol error"));
            QVERIFY(b.p->hub()->avoided(up.root, liar.n->id()));   // 4 h, no ban
            QVERIFY(!b.p->node()->banned(liar.n->id()));
        }
    }

    // 12: below 20 KiB/s of upload limit, at most 3, 4 or 5 times that down, without a download limit too
    void ratioRule()
    {
        QCOMPARE(SourceHub::ratioLimit(0), qint64(0));
        QCOMPARE(SourceHub::ratioLimit(20 * 1024), qint64(0));
        QCOMPARE(SourceHub::ratioLimit(3 * 1024), qint64(9 * 1024));
        QCOMPARE(SourceHub::ratioLimit(4 * 1024), qint64(16 * 1024));
        QCOMPARE(SourceHub::ratioLimit(10 * 1024), qint64(50 * 1024));
        Limits l;
        l.up = 16 * 1024;                              // 80 KiB/s down at most
        User a, b;
        b.limiter = &l;
        b.make();
        const QByteArray content = randomBytes(2 * int(kBlock));
        a.p->setSharedFiles({a.lib.add("debian-test.iso", content)});
        a.p->start();
        b.p->start();
        const FileHashes h = hashesOf(mx::hash::Blake3::hash(content));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 10000);
        Client c(b.p->openSource("d", h, content.size(), sourceOf(a)), content.size());
        c.s->open();
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 10000);
        QElapsedTimer t;
        t.start();
        c.s->request(0, content.size());
        QTRY_COMPARE_WITH_TIMEOUT(c.done, qint64(content.size()), 20000);
        QVERIFY(c.got == content);
        // 512 KiB at 80 KiB/s with half a second of burst: 6 s
        QVERIFY2(t.elapsed() > 5500, qPrintable(QString::number(t.elapsed())));
        // review of 7a1cfb8: the ratio rule is asked first, so the limiter gave no token that was not used
        QCOMPARE(l.acquiredDown, l.fileDown);
        l.up = 0;
        QCOMPARE(b.p->hub()->ratioGrant(1 << 20, &l), qint64(1 << 20));
    }

    // Bug 7: the uploader keeps a place 30 min after a lost connection, and a slot 30 s after its stream closed
    // 12.2, 12.3 as the uploader: a piece that cannot be read, or not within 45 s, is cleared from `have` and its
    // ranges are no longer outstanding, the stream stays; the block being read counts as outstanding; more ranges
    // than allowed are DENIED; BadBlock is acted on only for a block sent lately, once per block, never answered
    void uploaderReadsAndBadBlocks()
    {
        Node::setSecondForTests(20);                   // 45 s are 0.9 s
        User a;
        const QByteArray content = randomBytes(int(2 * kPiece));
        a.p->setSharedFiles({a.lib.add("debian-test.iso", content)});
        a.p->start();
        const QByteArray root = mx::hash::Blake3::hash(content);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + root.toHex())), 10000);
        a.lib.failAt = kPiece + 3 * kBlock;
        a.lib.hangAt = 2 * kBlock;
        Node::Options o;
        o.network = kNet;
        Node d(Identity::generate(), o);
        auto *s = new QUdpSocket;
        QVERIFY(s->bind(QHostAddress::LocalHost, 0));
        d.start(s);
        QPointer<QuicConn> c;
        d.reach(PeerAddr{a.p->node()->id(), a.p->node()->adopted(), {}}, [&](QuicConn *x) { c = x; });
        QTRY_VERIFY_WITH_TIMEOUT(c, 10000);
        struct In { int type; QByteArray body, raw; };
        QList<In> in;
        FrameReader r;
        QuicStream *q = nullptr;
        const auto open = [&] {
            in.clear();
            r = FrameReader();
            q = c->openStream();
            QObject::connect(q, &QuicStream::readyRead, q, [&, q] {
                r.feed(q->readAll());
                for (;;) {
                    if (!in.isEmpty() && in.last().type == int(Msg::Block)) {
                        BlockMsg b;
                        b.parse(in.last().body);
                        if (in.last().raw.size() < qsizetype(b.size)) {
                            in.last().raw += r.takeRaw(qint64(b.size) - in.last().raw.size());
                            if (in.last().raw.size() < qsizetype(b.size)) return;
                        }
                    }
                    int t = 0;
                    QByteArray body;
                    if (r.next(&t, &body) != FrameReader::Frame) return;
                    in << In{t, body, {}};
                }
            });
            FileRequestMsg m;
            m.root = root;
            q->write(frame(Msg::FileRequest, m.encode()));
        };
        const auto ask = [&](QList<quint64> offs) {
            BlockRequestMsg m;
            for (quint64 o : offs) {
                m.offset << o;
                m.length << quint64(kBlock);
            }
            q->write(frame(Msg::BlockRequest, m.encode()));
        };
        const auto lastHave = [&]() -> QByteArray {
            for (qsizetype i = in.size() - 1; i >= 0; --i) {
                FileStatusMsg f;
                if (in[i].type == int(Msg::FileStatus) && f.parse(in[i].body) && f.have) return *f.have;
            }
            return "none";
        };
        open();
        QTRY_VERIFY_WITH_TIMEOUT(!in.isEmpty(), 10000);
        ask({quint64(kPiece + 3 * kBlock)});           // unreadable
        QTRY_COMPARE_WITH_TIMEOUT(lastHave(), QByteArray::fromHex("fd"), 10000);
        ask({0});                                      // the stream goes on
        QTRY_VERIFY_WITH_TIMEOUT(!in.isEmpty() && in.last().type == int(Msg::Block) && in.last().raw.size() == kBlock, 10000);
        QCOMPARE(in.last().raw, content.left(int(kBlock)));
        const auto bad = [&](quint64 off) {
            BlockMsg b;
            b.offset = off;
            q->write(frame(Msg::BadBlock, b.encode()));
        };
        const qsizetype frames = in.size();
        bad(0);
        QTRY_COMPARE_WITH_TIMEOUT(a.p->uploads()->badChecks(), 1, 5000);
        bad(0);                                        // the same block within the hour
        bad(quint64(kBlock));                          // never sent to it
        QTest::qWait(500);
        QCOMPARE(a.p->uploads()->badChecks(), 1);
        QCOMPARE(in.size(), frames);                   // never answered
        // the block being read is outstanding: with 16 more, 17
        ask({quint64(2 * kBlock)});
        QList<quint64> more;
        for (int i = 4; i < 16; ++i) more << quint64(i * kBlock);
        for (int i = 16; i < 20; ++i) more << quint64(i * kBlock);
        ask(more);
        QTRY_VERIFY_WITH_TIMEOUT(!in.isEmpty() && in.last().type == int(Msg::Error), 10000);
        ErrorMsg e;
        QVERIFY(e.parse(in.last().body));
        QCOMPARE(e.code, Err::Denied);
        // a read that hangs counts as unreadable after 45 s
        open();
        QTRY_VERIFY_WITH_TIMEOUT(!in.isEmpty(), 10000);
        QCOMPARE(lastHave(), QByteArray::fromHex("fd"));   // told at once in the first FileStatus
        ask({quint64(2 * kBlock)});
        QTRY_COMPARE_WITH_TIMEOUT(lastHave(), QByteArray::fromHex("fc"), 10000);
        // more ranges than may be outstanding in one request: DENIED, not MALFORMED
        open();
        QTRY_VERIFY_WITH_TIMEOUT(!in.isEmpty(), 10000);
        QList<quint64> many;
        for (int i = 0; i < 70; ++i) many << quint64((i % 32) * kBlock);
        ask(many);
        QTRY_VERIFY_WITH_TIMEOUT(!in.isEmpty() && in.last().type == int(Msg::Error), 10000);
        QVERIFY(e.parse(in.last().body));
        QCOMPARE(e.code, Err::Denied);
    }
    // 12.4: a HashRequest not answered within 30 s, or answered NOT_FOUND, is not asked again on that stream;
    // 12.5: only block bytes are progress, a FileStatus now and then does not keep a stalled stream
    void hashesAndStall()
    {
        Node::setSecondForTests(20);                   // 30 s are 0.6 s, 60 s 1.2 s
        User b;
        b.p->start();
        {
            FakeUp up(randomBytes(int(3 * kBlock)));
            up.hashMode = 1;
            Client c(b.p->openSource("d", hashesOf(up.root), up.content.size(), up.source()), up.content.size());
            auto *src = static_cast<Ed3kSource *>(c.s.get());
            c.s->open();
            QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 10000);
            c.s->request(0, kBlock);
            QTRY_VERIFY_WITH_TIMEOUT(src->waitsForValues(), 5000);
            QTest::qWait(900);                         // 45 s
            QVERIFY(!src->waitsForValues());           // given up after 30 s
            QTRY_COMPARE_WITH_TIMEOUT(c.s->state(), RangeSource::Failed, 5000);
            QCOMPARE(up.hashRequests, 1);
        }
        {
            FakeUp up(randomBytes(int(3 * kBlock)));
            up.hashMode = 2;
            Client c(b.p->openSource("d", hashesOf(up.root), up.content.size(), up.source()), up.content.size());
            c.s->open();
            QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 10000);
            c.s->request(0, kBlock);
            QTRY_COMPARE_WITH_TIMEOUT(up.hashRequests, 1, 5000);
            QTRY_COMPARE_WITH_TIMEOUT(c.s->state(), RangeSource::Failed, 5000);
            QCOMPARE(up.hashRequests, 1);              // not asked again on that stream
        }
        {
            FakeUp up(randomBytes(int(kBlock)));       // one block: no values needed
            up.hold = true;
            Client c(b.p->openSource("d", hashesOf(up.root), up.content.size(), up.source()), up.content.size());
            c.s->open();
            QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 10000);
            QObject::connect(&up.pinger, &QTimer::timeout, &up.pinger, [&] {
                if (!up.streams.isEmpty() && up.streams.last()) up.status(up.streams.last(), false, 0, 0);
            });
            up.pinger.start(200);                      // every 10 s
            c.s->request(0, kBlock);
            QTRY_COMPARE_WITH_TIMEOUT(c.s->state(), RangeSource::Failed, 5000);
            QCOMPARE(c.s->stateText(), QString("Timed Out"));
        }
    }
    void uploaderKeepsPlaces()
    {
        Node::setSecondForTests(20);                   // 30 s are 0.6 s, 30 min 36 s
        User a;
        const QByteArray content = randomBytes(2 * int(kBlock));
        a.p->setSharedFiles({a.lib.add("debian-test.iso", content)});
        a.p->start();
        const FileHashes h = hashesOf(mx::hash::Blake3::hash(content));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 10000);
        std::vector<std::unique_ptr<User>> users;
        std::vector<std::unique_ptr<Client>> cs;
        for (int i = 0; i < 6; ++i) {                  // four slots, then the queue
            users.push_back(std::make_unique<User>());
            users.back()->p->start();
            cs.push_back(std::make_unique<Client>(users.back()->p->openSource("d", h, content.size(), sourceOf(a)), content.size()));
            cs.back()->s->open();
            QTRY_VERIFY_WITH_TIMEOUT(cs.back()->ready() || cs.back()->s->state() == RangeSource::Queued, 10000);
        }
        QCOMPARE(cs[4]->s->stateText(), QString("Remotely Queued (1)"));
        QCOMPARE(cs[5]->s->stateText(), QString("Remotely Queued (2)"));
        // the first in the queue loses its connection and comes back: first again
        users[4]->p->stop();
        QTest::qWait(300);
        users[4]->p->start();
        cs[4] = std::make_unique<Client>(users[4]->p->openSource("d", h, content.size(), sourceOf(a)), content.size());
        cs[4]->s->open();
        QTRY_COMPARE_WITH_TIMEOUT(cs[4]->s->state(), RangeSource::Queued, 10000);
        QCOMPARE(cs[4]->s->stateText(), QString("Remotely Queued (1)"));
        // a slot holder closes its stream and opens a new one within 30 s: the slot is still its own
        cs[0]->s->close();
        cs[0] = std::make_unique<Client>(users[0]->p->openSource("d", h, content.size(), sourceOf(a)), content.size());
        cs[0]->s->open();
        QTRY_VERIFY_WITH_TIMEOUT(cs[0]->ready(), 10000);
        QCOMPARE(cs[4]->s->state(), RangeSource::Queued);
        // one that does not come back within 30 s loses the slot: the first in the queue gets it
        cs[1]->s->close();
        QTRY_VERIFY_WITH_TIMEOUT(cs[4]->ready(), 10000);
        QCOMPARE(cs[5]->s->state(), RangeSource::Queued);
    }

    // review of 7a1cfb8, 4: a slot holder that loses its connection and comes back had its turn: it waits behind
    // those who were waiting
    void slotHolderBackWaitsBehind()
    {
        Node::setSecondForTests(20);
        User a;
        const QByteArray content = randomBytes(2 * int(kBlock));
        a.p->setSharedFiles({a.lib.add("debian-test.iso", content)});
        a.p->start();
        const FileHashes h = hashesOf(mx::hash::Blake3::hash(content));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(a.dir.filePath("ed3k/trees/" + h.blake3.toHex())), 10000);
        std::vector<std::unique_ptr<User>> users;
        std::vector<std::unique_ptr<Client>> cs;
        for (int i = 0; i < 6; ++i) {
            users.push_back(std::make_unique<User>());
            users.back()->p->start();
            cs.push_back(std::make_unique<Client>(users.back()->p->openSource("d", h, content.size(), sourceOf(a)), content.size()));
            cs.back()->s->open();
            QTRY_VERIFY_WITH_TIMEOUT(cs.back()->ready() || cs.back()->s->state() == RangeSource::Queued, 10000);
        }
        QVERIFY(cs[0]->ready());
        QCOMPARE(cs[5]->s->stateText(), QString("Remotely Queued (2)"));
        users[0]->p->stop();                           // the holder's connection is lost mid-turn
        QTRY_VERIFY_WITH_TIMEOUT(cs[4]->ready(), 10000);
        QCOMPARE(cs[5]->s->state(), RangeSource::Queued);       // first in the queue now
        users[0]->p->start();
        cs[0] = std::make_unique<Client>(users[0]->p->openSource("d", h, content.size(), sourceOf(a)), content.size());
        cs[0]->s->open();
        QTRY_COMPARE_WITH_TIMEOUT(cs[0]->s->state(), RangeSource::Queued, 10000);
        QCOMPARE(cs[0]->s->stateText(), QString("Remotely Queued (2)"));   // behind it
    }
};

QTEST_GUILESS_MAIN(TstEd3kQueue)
#include "tst_ed3k_queue.moc"
