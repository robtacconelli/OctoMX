// SPDX-License-Identifier: GPL-3.0-or-later
#include "ed3k_count.h"

#include <QtCore/QLoggingCategory>
#include <QtCore/QRandomGenerator>
#include <QtCore/QStringList>
#include <cmath>

#include "ed3k_wire.h"

namespace mx::ed3k {

Q_STATIC_LOGGING_CATEGORY(lcEd3kCount, "mx.ed3k", QtInfoMsg)   // [ed3kcount-617]

namespace {
// [ed3kcount-617] the names of Kind (ed3k_wire.h), in its order; the last one for a kind this code does not know
const char *const kRecordNames[Traffic::kRecordKinds] = {"source", "keyword", "note", "head", "member", "live", "sub",
                                                         "hidden", "part", "friend", "anon", "gate", "alias", "name",
                                                         "claim", "mail", "proxy", "svc", "unknown"};
const char *const kClassNames[Traffic::StoreFirst] = {"other", "hello", "routing", "search", "punch", "reach", "index", "filectl"};
const char *const kWireNames[Traffic::WireKinds] = {"handshake", "quic", "probe", "stray"};
} // namespace

QString Traffic::recordName(int kind) { return QString::fromLatin1(kRecordNames[recordSlot(kind)]); }

QString Traffic::className(int c)
{
    if (c >= 0 && c < StoreFirst) return QString::fromLatin1(kClassNames[c]);
    if (c >= StoreFirst && c < FetchFirst) return QStringLiteral("store.") + QString::fromLatin1(kRecordNames[c - StoreFirst]);
    if (c >= FetchFirst && c < Classes) return QStringLiteral("fetch.") + QString::fromLatin1(kRecordNames[c - FetchFirst]);
    return QStringLiteral("other");
}

QString Traffic::wireName(int w) { return w >= 0 && w < WireKinds ? QString::fromLatin1(kWireNames[w]) : QStringLiteral("stray"); }

int Traffic::classOf(int type, QByteArrayView body)
{
    switch (Msg(type)) {
    case Msg::Hello: return Hello;
    case Msg::Punch:
    case Msg::Relay: return Punch;
    case Msg::ReachTest: return Reach;
    case Msg::FileRequest:
    case Msg::FileStatus:
    case Msg::BlockRequest:
    case Msg::Block:
    case Msg::HashRequest:
    case Msg::HashAnswer:
    case Msg::SlotOffer:
    case Msg::BadBlock: return FileControl;
    case Msg::KadRequest: {
        int kind = 0;
        bool search = false, store = false;
        PbReader r(body);
        while (r.next()) {
            if (r.field() == 3 && r.isNum()) kind = r.num() <= 1000 ? int(r.num()) : 1000;
            else if (r.field() == 4 && r.isBytes()) search = true;
            else if (r.field() == 5 && r.isBytes()) store = true;
        }
        if (kind == 0) return Routing;
        if (store) return StoreFirst + recordSlot(kind);
        if (search) return kind == int(Kind::Keyword) ? Search : FetchFirst + recordSlot(kind);
        return Routing;
    }
    default: return Other;
    }
}

int Traffic::storeRecords(QByteArrayView kadRequest)
{
    PbReader r(kadRequest);
    int n = 0;
    while (r.next()) {
        if (r.field() != 5 || !r.isBytes()) continue;
        PbReader s(r.view());
        while (s.next()) {
            switch (s.field()) {
            case 1: case 2: case 3: case 5: case 7: case 9: case 10: case 11: case 13: case 15: ++n; break;
            default: break;
            }
        }
    }
    return n;
}

void Traffic::answerResults(QByteArrayView kadAnswer, int *busy, int *declined, bool *responsible)
{
    *busy = *declined = 0;
    *responsible = false;
    const auto one = [&](quint64 v) {
        *busy += v == quint64(BusyResult);
        *declined += v == quint64(Declined);
    };
    PbReader r(kadAnswer);
    while (r.next()) {
        if (r.field() == 3 && r.isNum()) *responsible = r.num() != 0;
        if (r.field() != 10) continue;
        if (r.isNum()) {
            one(r.num());
            continue;
        }
        if (!r.isBytes()) continue;
        const QByteArrayView v = r.view();
        for (qsizetype p = 0; p < v.size();) {
            quint64 x = 0;
            const int k = PbReader::varint(v.sliced(p), &x);
            if (k <= 0) break;
            one(x);
            p += k;
        }
    }
}

// ---------------------------------------------------------------- distinct node IDs
NodeSketch::NodeSketch() : m_bits(kBits / 64, 0), m_seed(size_t(QRandomGenerator::global()->generate64())) {}

bool NodeSketch::add(QByteArrayView id)
{
    const size_t h = qHash(id, m_seed) % size_t(kBits);
    quint64 &w = m_bits[h / 64];
    const quint64 bit = quint64(1) << (h % 64);
    if (w & bit) return true;
    w |= bit;
    ++m_set;
    return false;
}

qint64 NodeSketch::estimate() const
{
    const qint64 zeros = kBits - m_set;
    if (zeros <= 0) return m_set;                              // full: a lower bound
    return qMax<qint64>(m_set, qint64(std::llround(double(kBits) * std::log(double(kBits) / double(zeros)))));
}

// ---------------------------------------------------------------- the log lines
namespace {

struct Part { QString name; qint64 in = 0, out = 0; };

// every class and wire kind, in the order of the line; their sum is the wire total (but for a negative "quic", shown 0)
QList<Part> parts(const Counters &c)
{
    QList<Part> l;
    const auto add = [&l](const QString &n, qint64 in, qint64 out) { l << Part{n, in, out}; };
    add(Traffic::wireName(Traffic::Handshake), c.wire[0][Traffic::Handshake], c.wire[1][Traffic::Handshake]);
    qint64 streams[2] = {};
    for (int k = 0; k < Traffic::Classes; ++k)
        for (int d = 0; d < 2; ++d) streams[d] += c.bytes[d][k];
    for (int k = Traffic::Hello; k < Traffic::Classes; ++k) {
        if (k == Traffic::FileControl) {
            // the file data in the transfers' streams, as the plugin counted it; the rest is their control
            const qint64 dataIn = qBound<qint64>(0, c.fileData[0], c.bytes[0][k]), dataOut = qBound<qint64>(0, c.fileData[1], c.bytes[1][k]);
            add(Traffic::className(k), c.bytes[0][k] - dataIn, c.bytes[1][k] - dataOut);
            add(QStringLiteral("filedata"), dataIn, dataOut);
            continue;
        }
        add(Traffic::className(k), c.bytes[0][k], c.bytes[1][k]);
    }
    add(Traffic::className(Traffic::Other), c.bytes[0][Traffic::Other], c.bytes[1][Traffic::Other]);
    add(Traffic::wireName(Traffic::Probe), c.wire[0][Traffic::Probe], c.wire[1][Traffic::Probe]);
    add(Traffic::wireName(Traffic::Stray), c.wire[0][Traffic::Stray], c.wire[1][Traffic::Stray]);
    add(Traffic::wireName(Traffic::Data), qMax<qint64>(0, c.wire[0][Traffic::Data] - streams[0]),
        qMax<qint64>(0, c.wire[1][Traffic::Data] - streams[1]));
    return l;
}

qint64 wireTotal(const Counters &c, int d)
{
    qint64 n = 0;
    for (int w = 0; w < Traffic::WireKinds; ++w) n += c.wire[d][w];
    return n;
}

QString joined(const QStringList &l) { return l.isEmpty() ? QStringLiteral("none") : l.join(QLatin1String(", ")); }

} // namespace

bool writeCounterLines(const Counters &c, const HeldAndOwn &h)
{
    const qint64 inAll = wireTotal(c, 0), outAll = wireTotal(c, 1);
    if (inAll <= 0 && outAll <= 0) return false;
    QStringList byKind, exchanges, busyOut, busyIn, held;
    for (const Part &p : parts(c))
        if (p.in > 0 || p.out > 0) byKind << QStringLiteral("%1 %2/%3").arg(p.name, QString::number(p.in), QString::number(p.out));
    for (int k = 0; k < Traffic::Classes; ++k) {
        if (c.asked[k] || c.asking[k])
            exchanges << QStringLiteral("%1 %2/%3").arg(Traffic::className(k), QString::number(c.asked[k]), QString::number(c.asking[k]));
        if (c.busySent[k]) busyOut << QStringLiteral("%1 %2").arg(Traffic::className(k), QString::number(c.busySent[k]));
        if (c.busyReceived[k]) busyIn << QStringLiteral("%1 %2").arg(Traffic::className(k), QString::number(c.busyReceived[k]));
    }
    qint64 busySent = 0, busyReceived = 0;
    for (int k = 0; k < Traffic::Classes; ++k) {
        busySent += c.busySent[k];
        busyReceived += c.busyReceived[k];
    }
    for (int r = 0; r < Traffic::kRecordKinds; ++r)
        if (h.held[r]) held << QStringLiteral("%1 %2 (%3 bytes)").arg(Traffic::recordName(r + 1), QString::number(h.held[r]), QString::number(h.heldBytes[r]));
    qint64 dgrams[2] = {};
    for (int w = 0; w < Traffic::WireKinds; ++w)
        for (int d = 0; d < 2; ++d) dgrams[d] += c.datagrams[d][w];
    qCInfo(lcEd3kCount).noquote() << QStringLiteral("ed3k traffic by kind since the start, bytes in/out: %1; datagrams %2/%3; all %4/%5")
                                         .arg(joined(byKind), QString::number(dgrams[0]), QString::number(dgrams[1]), QString::number(inAll),
                                              QString::number(outAll));
    qCInfo(lcEd3kCount).noquote()
        << QStringLiteral("ed3k counts since the start: exchanges asked/asking %1; BUSY answered %2 (%3), BUSY received %4 (%5); "
                          "store results BUSY %6 and DECLINED %7 given, BUSY %8 and DECLINED %9 received; records in stores %10 "
                          "received, %11 sent; not responsible for %12 stores and %13 fetches or searches; connections in %14 "
                          "(refused %15, without a request %16), out %17 (failed %18, without a request %19); nodes seen about %20, "
                          "connections in from nodes seen before %21, from new ones %22; held for others: %23; own records: %24 "
                          "source records out, %25 keyword parts, %26 store lookups (%27 of sources)")
               .arg(joined(exchanges), QString::number(busySent), joined(busyOut), QString::number(busyReceived), joined(busyIn),
                    QString::number(c.recordsBusySent), QString::number(c.recordsDeclinedSent), QString::number(c.recordsBusyReceived),
                    QString::number(c.recordsDeclinedReceived), QString::number(c.storeRecordsIn), QString::number(c.storeRecordsOut),
                    QString::number(c.notResponsibleStores), QString::number(c.notResponsibleFetches), QString::number(c.connIn),
                    QString::number(c.connInRefused), QString::number(c.connInIdle), QString::number(c.connOut),
                    QString::number(c.connOutFailed), QString::number(c.connOutIdle), QString::number(c.nodes.estimate()),
                    QString::number(c.inFromKnown), QString::number(c.inFromNew), joined(held), QString::number(h.sourcesOut),
                    QString::number(h.keywordParts), QString::number(h.storeLookups), QString::number(h.sourceLookups));
    return true;
}

QVariantMap counterMap(const Counters &c, const HeldAndOwn &h)
{
    QVariantMap m;
    for (const Part &p : parts(c)) {
        m.insert(QStringLiteral("in.") + p.name, p.in);
        m.insert(QStringLiteral("out.") + p.name, p.out);
    }
    for (int k = 0; k < Traffic::Classes; ++k) {
        m.insert(QStringLiteral("asked.") + Traffic::className(k), c.asked[k]);
        m.insert(QStringLiteral("asking.") + Traffic::className(k), c.asking[k]);
        m.insert(QStringLiteral("busySent.") + Traffic::className(k), c.busySent[k]);
        m.insert(QStringLiteral("busyReceived.") + Traffic::className(k), c.busyReceived[k]);
    }
    // the stream bytes of the file transfers before the split, and the wire's short-header bytes before "quic"
    m.insert(QStringLiteral("streams.in"), [&] { qint64 n = 0; for (qint64 b : c.bytes[0]) n += b; return n; }());
    m.insert(QStringLiteral("streams.out"), [&] { qint64 n = 0; for (qint64 b : c.bytes[1]) n += b; return n; }());
    m.insert(QStringLiteral("wire.in"), wireTotal(c, 0));
    m.insert(QStringLiteral("wire.out"), wireTotal(c, 1));
    m.insert(QStringLiteral("wire.data.in"), c.wire[0][Traffic::Data]);
    m.insert(QStringLiteral("wire.data.out"), c.wire[1][Traffic::Data]);
    for (int w = 0; w < Traffic::WireKinds; ++w) {
        m.insert(QStringLiteral("datagrams.in.") + Traffic::wireName(w), c.datagrams[0][w]);
        m.insert(QStringLiteral("datagrams.out.") + Traffic::wireName(w), c.datagrams[1][w]);
    }
    m.insert(QStringLiteral("recordsBusySent"), c.recordsBusySent);
    m.insert(QStringLiteral("recordsDeclinedSent"), c.recordsDeclinedSent);
    m.insert(QStringLiteral("recordsBusyReceived"), c.recordsBusyReceived);
    m.insert(QStringLiteral("recordsDeclinedReceived"), c.recordsDeclinedReceived);
    m.insert(QStringLiteral("storeRecordsIn"), c.storeRecordsIn);
    m.insert(QStringLiteral("storeRecordsOut"), c.storeRecordsOut);
    m.insert(QStringLiteral("notResponsibleStores"), c.notResponsibleStores);
    m.insert(QStringLiteral("notResponsibleFetches"), c.notResponsibleFetches);
    m.insert(QStringLiteral("connIn"), c.connIn);
    m.insert(QStringLiteral("connInRefused"), c.connInRefused);
    m.insert(QStringLiteral("connInIdle"), c.connInIdle);
    m.insert(QStringLiteral("connOut"), c.connOut);
    m.insert(QStringLiteral("connOutFailed"), c.connOutFailed);
    m.insert(QStringLiteral("connOutIdle"), c.connOutIdle);
    m.insert(QStringLiteral("inFromKnown"), c.inFromKnown);
    m.insert(QStringLiteral("inFromNew"), c.inFromNew);
    m.insert(QStringLiteral("nodesSeen"), c.nodes.estimate());
    for (int r = 0; r < Traffic::kRecordKinds; ++r) {
        m.insert(QStringLiteral("held.") + Traffic::recordName(r + 1), h.held[r]);
        m.insert(QStringLiteral("heldBytes.") + Traffic::recordName(r + 1), h.heldBytes[r]);
    }
    m.insert(QStringLiteral("own.sourcesOut"), h.sourcesOut);
    m.insert(QStringLiteral("own.keywordParts"), h.keywordParts);
    m.insert(QStringLiteral("own.storeLookups"), h.storeLookups);
    m.insert(QStringLiteral("own.sourceLookups"), h.sourceLookups);
    return m;
}

} // namespace mx::ed3k
