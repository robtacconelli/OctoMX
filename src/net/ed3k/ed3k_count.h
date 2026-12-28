// SPDX-License-Identifier: GPL-3.0-or-later
// [ed3kcount-617] ed3k: what a node sends and receives by kind of message since the start, and a few counts that tell
// who talks to it and why (the log's lines beside the traffic line, Ed3kPlugin::debugInfo()). Plain integers of the
// thread that owns the node: no lock and no allocation per message. Only counts: no node ID, address or name is kept.
//
// Two layers add up to the network's total. On the wire (QuicEndpoint): datagrams of the handshake (long header,
// fragments), of established connections (short header), PROBEs, and what is no ed3k datagram. In the streams
// (QuicStream): the bytes of each exchange, by the kind of its first frame. The wire bytes of established connections
// less the stream bytes are QUIC's own (packet headers and AEAD tags, acknowledgements, flow control, resends,
// padding) and the masking of 4.5: "quic" in the log. Measured on loopback: about 40 bytes a full datagram of a
// transfer (3.6 % of a download), 65 to 80 bytes a datagram on small Kad exchanges (35 to 55 % of their bytes); the
// line gives the datagram count to judge it by. Stream bytes counted before their datagram left can make "quic" 0
// for a moment (it is never negative: the parts then exceed the total by those bytes).
#pragma once

#include <QtCore/QByteArrayView>
#include <QtCore/QString>
#include <QtCore/QVariantMap>
#include <vector>

namespace mx::ed3k {

struct Traffic {
    // record kinds as Kind numbers them (1 SOURCE .. 18 SVC), and one slot for a kind this code does not know
    static constexpr int kRecordKinds = 19;
    enum Class : int {
        Other = 0,                      // no frame yet, a type this node does not know, an exchange that failed early
        Hello,                          // Hello (5.5), both sides
        Routing,                        // KadRequest of kind NONE, or of a kind without search or store (10.4 walk)
        Search,                         // KadRequest KEYWORD with a search (10.3 keyword search)
        Punch,                          // Punch and Relay (9.4, 9.5)
        Reach,                          // ReachTest (9.3); the PROBE datagrams are on the wire (Wire::Probe)
        Index,                          // a KadRequest of ours to a node whose Hello says INDEX (11), any kind
        FileControl,                    // FileRequest .. BadBlock of a transfer; file data split off by the plugin
        StoreFirst,                     // + record kind - 1: a KadRequest with a store
        FetchFirst = StoreFirst + kRecordKinds,   // + record kind - 1: a KadRequest with a search, not KEYWORD
        Classes = FetchFirst + kRecordKinds
    };
    enum Wire : int { Handshake = 0, Data, Probe, Stray, WireKinds };
    static int recordSlot(int kind) { return kind >= 1 && kind < kRecordKinds ? kind - 1 : kRecordKinds - 1; }
    static QString className(int c);    // "routing", "store.note", "fetch.live", ...: a fixed name of this table
    static QString wireName(int w);     // "handshake", "quic", "probe", "stray"
    static QString recordName(int kind);   // "source", "keyword", ... "svc", "unknown"
    // the class of an exchange by its first frame: type and body (a KadRequest is looked at, not parsed: no copy)
    static int classOf(int type, QByteArrayView body);
    // a KadRequest's store: record fields in it (10.3: 1, 2, 3, 5, 7, 9, 10, 11, 13, 15)
    static int storeRecords(QByteArrayView kadRequest);
    // a KadAnswer: its results BUSY and DECLINED (10.3), and whether it says responsible
    static void answerResults(QByteArrayView kadAnswer, int *busy, int *declined, bool *responsible);
};

// [ed3kcount-617] distinct node IDs, roughly: one bit per ID in a fixed table (64 KiB, made once), a count by linear
// counting (accurate to a few percent while less than about half the bits are set, more than a million IDs). An ID
// whose bit is set already counts as "seen before"; with n IDs seen, a new one is taken for a known one in about
// n / 524288 of the cases. The IDs themselves are not kept
class NodeSketch {
public:
    NodeSketch();
    bool add(QByteArrayView id);        // true: seen before (or a collision)
    qint64 estimate() const;
private:
    static constexpr int kBits = 1 << 19;
    std::vector<quint64> m_bits;
    size_t m_seed = 0;
    int m_set = 0;
};

// [ed3kcount-617] the counters of one node; the plugin keeps one over restarts of its node (the traffic line counts
// since the start of the program)
struct Counters {
    qint64 bytes[2][Traffic::Classes] = {};      // [0] in, [1] out: stream bytes by class
    qint64 asked[Traffic::Classes] = {};         // exchanges the peer opened, by class
    qint64 asking[Traffic::Classes] = {};        // exchanges we opened
    qint64 wire[2][Traffic::WireKinds] = {};     // datagram bytes (UDP payload, as the traffic callback counts them)
    qint64 datagrams[2][Traffic::WireKinds] = {};   // and how many
    qint64 fileData[2] = {};                     // file bytes taken from and written to transfers (the plugin)
    qint64 busySent[Traffic::Classes] = {};      // Error{BUSY} we answered, by the class of the request
    qint64 busyReceived[Traffic::Classes] = {};  // Error{BUSY} answered to our requests
    qint64 recordsBusySent = 0, recordsDeclinedSent = 0;           // store results we gave
    qint64 recordsBusyReceived = 0, recordsDeclinedReceived = 0;   // store results we got
    qint64 storeRecordsIn = 0, storeRecordsOut = 0;                // record fields in the Stores we got and sent
    qint64 notResponsibleStores = 0, notResponsibleFetches = 0;    // record requests answered as not responsible
    qint64 connIn = 0, connInRefused = 0, connInIdle = 0;          // handshakes from others; closed by 4.6 limits; no request
    qint64 connOut = 0, connOutFailed = 0, connOutIdle = 0;        // dials; no handshake; no request
    qint64 inFromKnown = 0, inFromNew = 0;                         // accepted connections by whether the ID was seen before
    NodeSketch nodes;                                              // IDs of every connection with a handshake
};

// [ed3kcount-617] what the plugin adds from outside the node: its own records and those it holds for others
struct HeldAndOwn {
    qint64 held[Traffic::kRecordKinds] = {};     // records held for others by kind (live ones)
    qint64 heldBytes[Traffic::kRecordKinds] = {};
    qint64 sourcesOut = 0, keywordParts = 0, storeLookups = 0, sourceLookups = 0;
};

// [ed3kcount-617] the two log lines (only when something was counted; false: nothing written), and the same numbers for
// tests (keys "in.<class>", "out.<class>", "asked.<class>", "asking.<class>", "wire.in", "wire.out", ...)
bool writeCounterLines(const Counters &c, const HeldAndOwn &h);
QVariantMap counterMap(const Counters &c, const HeldAndOwn &h);

} // namespace mx::ed3k
