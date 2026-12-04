// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k: one peer as a source of one file (Protocol.md 12, the downloader's side). The engine gets only
// bytes that were verified: a 256 KiB block is checked against the file's root before any of it is
// handed on, so a bad block has a known sender.
#pragma once

#include <QtCore/QHash>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <memory>

#include "ed3k_node.h"
#include "mx/plugin.h"

namespace mx::ed3k {

// Verified hash values of one file under one size, shared by its sources.
struct FileValues {
    QByteArray root;
    qint64 size = 0;
    QHash<qint64, QByteArray> cv;                    // block -> value
    QHash<QByteArray, qint64> refused;               // node ID -> not a source before (ms)
    bool sizeProven = false;                         // a block passed under this size
};

class Ed3kSource : public RangeSource {
    Q_OBJECT
public:
    Ed3kSource(Node *n, RateLimiter *limiter, std::shared_ptr<FileValues> f, const PeerAddr &peer, const SearchSource &desc);
    ~Ed3kSource() override;
    SearchSource descriptor() const override { return m_desc; }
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
signals:
    void ed2kHashSeen(const QByteArray &ed2k);       // a claim of the uploader
    void fileBytes(qint64 down);
    void badBlock(const QByteArray &nodeId);
private:
    struct Req { qint64 off = 0, len = 0, done = 0; };
    void setState(State s, const QString &text);
    void startStream(QuicConn *c);
    void readMore();
    bool onFrame(int type, const QByteArray &body);  // false: the stream is over
    void onStatus(const FileStatusMsg &s);
    void blockComplete();
    void askMore();
    void deliver();
    void fail(const QString &text, bool avoid = false);
    void endStream();

    QPointer<Node> m_node;                           // gone when the network is switched off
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
    QList<qint64> m_asked;                           // blocks outstanding at the uploader
    QByteArray m_have;                               // piece bitmap; missing bits are 1
    BlockMsg m_in;                                   // the block arriving now (size 0 = none)
    QByteArray m_inData;
    qint64 m_hashFirst = -1;
    int m_hashCount = 0, m_hashTries = 0;
    qint64 m_lastBytes = 0, m_rateAt = 0, m_rateBytes = 0;
    int m_rate = 0;
    bool m_known = false, m_slot = false;
    QTimer m_watch;
    QTimer m_again;
};

} // namespace mx::ed3k
