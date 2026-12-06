// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k: one peer as a source of one file (Protocol.md 12, the downloader's side). The engine gets only
// bytes that were verified: a 256 KiB block is checked against the file's root before any of it is
// handed on, so a bad block has a known sender.
#pragma once

#include <QtCore/QHash>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QTimer>
#include <memory>

#include "ed3k_node.h"
#include "mx/plugin.h"

namespace mx::ed3k {

class Ed3kSource;

// Verified hash values of one file under one size, shared by its sources.
struct FileValues {
    QByteArray root;
    qint64 size = 0;
    QHash<qint64, QByteArray> cv;                    // block -> value
    QSet<QByteArray> valuesFrom;                     // node IDs whose values are in cv
    bool sizeProven = false;                         // a block passed under this size
};

// What the sources of all downloads share (Protocol.md 12, 12.3 to 12.5):
// - who is not used as a source of which file, for 4 h, kept when the engine lets the source go and over a
//   restart (wall clock, in <dataDir>/avoid.txt);
// - one file stream per uploader: of several downloads at one uploader one talks to it at a time, the
//   others wait for their turn;
// - the uploaders we are queued at, so a SlotOffer finds the download it is for;
// - the ratio rule of 12: below 20 KiB/s of upload limit, at most 3, 4 or 5 times that down.
class SourceHub : public QObject {
    Q_OBJECT
public:
    explicit SourceHub(const QString &dataDir, QObject *parent = nullptr);
    bool avoided(const QByteArray &root, const QByteArray &node) const;
    void avoid(const QByteArray &root, const QByteArray &node, qint64 seconds = 4 * 3600);
    bool takeTurn(const QByteArray &node, Ed3kSource *s);     // true: s may open its stream now
    void leaveTurn(const QByteArray &node, Ed3kSource *s);    // the next one waiting gets it
    Ed3kSource *turnOf(const QByteArray &node) const;
    // another download waits for this uploader and wants ranges of it (not one that gave its turn away idle)
    bool othersWant(const QByteArray &node, const Ed3kSource *self) const;
    void queuedAt(const QByteArray &node);
    void slotOffer(Exchange *x, QuicConn *c, const QByteArray &body);
    // an offer no source can take yet, for a download that wants the file: kept until a source opens for it
    std::function<QString(const QByteArray &root)> wantedBy;   // root -> download ID; empty: none wants it
    bool takeParked(const QByteArray &node, const QByteArray &root, Exchange **x, QuicConn **c);
    // how much of `want` file bytes may come in now under the ratio rule: room asks, use takes
    qint64 ratioRoom(qint64 want, RateLimiter *limiter);
    void ratioUse(qint64 n, RateLimiter *limiter);
    qint64 ratioGrant(qint64 want, RateLimiter *limiter) { const qint64 n = ratioRoom(want, limiter); ratioUse(n, limiter); return n; }
    static qint64 ratioLimit(int uploadLimit);                // bytes/s, 0 = none
    static qint64 unixNow();
    static inline qint64 s_clockShift = 0;                    // tests: seconds added to the wall clock
signals:
    void offerWaits(const QString &downloadId, const mx::ed3k::PeerAddr &uploader);   // a source is wanted for it
private:
    struct Parked { QPointer<Exchange> x; QPointer<QuicConn> c; QByteArray root; };
    void save() const;
    QString m_path;
    QHash<QByteArray, qint64> m_avoid;                        // root + node ID -> until (Unix seconds)
    QHash<QByteArray, QList<QPointer<Ed3kSource>>> m_turns;  // node ID -> the source talking first, then the waiting
    QHash<QByteArray, qint64> m_queued;                       // node ID -> until (Node::now)
    QHash<QByteArray, Parked> m_parked;                       // node ID -> an offer waiting for a source
    qint64 m_tokens = 0, m_tokensAt = 0;
};

class Ed3kSource : public RangeSource {
    Q_OBJECT
public:
    Ed3kSource(Node *n, SourceHub *hub, RateLimiter *limiter, std::shared_ptr<FileValues> f, const PeerAddr &peer,
               const SearchSource &desc);
    ~Ed3kSource() override;
    SearchSource descriptor() const override;
    State state() const override { return m_state; }
    QString stateText() const override { return m_text; }
    QString clientName() const override;
    QList<QPair<qint64, qint64>> available() const override;
    qint64 preferredRequestSize() const override { return kBlock; }
    int maxPendingRequests() const override;
    void open() override;
    void request(qint64 offset, qint64 length) override;
    void cancelRequests() override;
    void close() override;
    QByteArray peerId() const { return m_peer.id; }
    // SourceHub: the turn at this uploader came; an uploader offers a slot (false: not taken here)
    void turnCame();
    bool takeOffer(Exchange *x, QuicConn *c);
    bool hasStream() const { return bool(m_x); }
    // waits for the uploader and wants it: one that gave it away with nothing to ask wants it again after 30 s
    // (the engine can give it ranges only once it has the uploader), so the holder, idle, hands it back
    bool wantsTurn() const { return m_waitTurn && (!m_yielded || Node::now() - m_yieldedAt >= 30 * Node::second()); }
    QByteArray root() const { return m_f->root; }
    qint64 comeBackIn() const;                       // ms until it asks the uploader again; -1 = no such wait
    bool waitsForValues() const { return m_hashFirst >= 0; }   // tests: a HashRequest is outstanding
signals:
    void ed2kHashSeen(const QByteArray &ed2k);       // a claim of the uploader
    void fileBytes(qint64 down);
    void badBlock(const QByteArray &nodeId);
private:
    struct Req { qint64 off = 0, len = 0, done = 0; };
    void setState(State s, const QString &text);
    void connectNow();
    void startStream(QuicConn *c, Exchange *offer = nullptr);
    void readMore();
    bool onFrame(int type, const QByteArray &body);  // false: the stream is over
    void onStatus(const FileStatusMsg &s);
    void blockComplete();
    bool takeBlock(qint64 b, const QByteArray &d);   // false: the source failed
    void verifyHeld();
    void askMore();
    void deliver();
    void comeBackAfter(qint64 seconds, const QString &text);
    void streamGone();
    void fail(const QString &text, bool avoid = false);
    void endStream();

    QPointer<Node> m_node;                           // gone when the network is switched off
    QPointer<SourceHub> m_hub;
    RateLimiter *m_limiter;
    std::shared_ptr<FileValues> m_f;
    PeerAddr m_peer;
    SearchSource m_desc;
    State m_state = Idle;
    QString m_text, m_agent;
    QPointer<Exchange> m_x;
    QPointer<QuicConn> m_conn;
    QList<Req> m_reqs;
    QHash<qint64, QByteArray> m_blocks;              // verified, not all handed on yet
    QHash<qint64, QByteArray> m_unverified;          // arrived while their values were not there (a false size)
    QList<qint64> m_asked;                           // blocks outstanding at the uploader
    QByteArray m_have;                               // piece bitmap; missing bits are 1
    BlockMsg m_in;                                   // the block arriving now (size 0 = none)
    QByteArray m_inData;
    qint64 m_hashFirst = -1, m_hashAt = 0;
    int m_hashCount = 0;
    qint64 m_idleSince = 0;                          // nothing asked of the uploader since then
    qint64 m_lastBytes = 0, m_heldSince = 0, m_rateAt = 0, m_rateBytes = 0, m_noValuesSince = 0;
    int m_rate = 0;
    quint32 m_rank = 0, m_recheck = 0;
    bool m_known = false, m_slot = false, m_named = false, m_waitTurn = false, m_noHashes = false;
    bool m_yielded = false;                          // gave the uploader away with nothing to ask
    qint64 m_yieldedAt = 0;
    QTimer m_watch;
    QTimer m_again;
    QTimer m_comeBack;                               // asks the uploader again at the time it said
};

} // namespace mx::ed3k
