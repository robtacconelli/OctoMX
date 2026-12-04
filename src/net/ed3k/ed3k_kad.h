// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k: node discovery and lookups (Protocol.md 10, extensions/ip-diversity.md), and the records an index
// node keeps for others (11): sources and keyword records.
#pragma once

#include <QtCore/QHash>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <functional>

#include "ed3k_node.h"

namespace mx::ed3k {

// Counts of hosts, sites and blocks in a set of contacts.
class Diversity {
public:
    Diversity(int host, int site, int block, bool named) : m_max{host, site, block}, m_named(named) {}
    bool fits(const Endpoint &e) const;
    void add(const Endpoint &e);
    bool take(const Endpoint &e) { const bool ok = fits(e); if (ok) add(e); return ok; }
private:
    int m_max[3];
    bool m_named;
    QHash<QByteArray, int> m_n;
};

// What an index node holds. Only sources and keyword records; everything is bounded.
class RecordStore {
public:
    explicit RecordStore(bool named) : m_named(named) {}
    StoreResult putSource(const QByteArray &target, const QByteArray &id, const PeerRec &p, const QString &name,
                          const Endpoint &from, qint64 nowSec);
    StoreResult putKeyword(const QByteArray &target, int level, const SignedMsg &s, const QByteArray &key,
                           const Endpoint &from, qint64 nowSec);
    void findSources(const QByteArray &target, quint32 offset, KadAnswerMsg *a, qint64 nowSec) const;
    void findFiles(const QByteArray &target, const QueryMsg &q, KadAnswerMsg *a, qint64 nowSec) const;
    void expire(qint64 nowSec);
    int files() const;
    int sources() const;
private:
    struct Source { PeerRec p; QString name; QByteArray host, site; qint64 expires = 0; };
    struct Entry { SignedMsg s; RecordMsg rec; QByteArray key, host, site; qint64 stored = 0; };
    int heldBy(const QByteArray &host) const { return m_perHost.value(host, 0); }
    void count(const QByteArray &host, int d);
    QHash<QByteArray, QHash<QByteArray, Source>> m_sources;             // target -> node ID
    QHash<QByteArray, QHash<QByteArray, QList<Entry>>> m_files;         // target -> root (3 publishers)
    QHash<QByteArray, int> m_perHost;
    bool m_named;
};

class Lookup;

class Kad : public QObject {
    Q_OBJECT
public:
    explicit Kad(Node *n);
    ~Kad() override;
    void start();
    void stop();
    void load(const QString &file) { m_file = file; }          // saved contacts; read at start()
    void save() const;

    // nodes the user named or a list held: candidates for the first contact
    void addSeed(const Contact &c, bool keep);
    void removeSeed(const QByteArray &id);
    void forgetKept() { m_kept.clear(); }
    QList<Contact> keptSeeds() const { return m_kept; }
    // the nodes of a signed node list file (bootstrap.md 2); false = not one, or of another network
    static bool readNodeList(const QByteArray &data, const QString &network, QList<Contact> *nodes);
    // the same, as candidates for the first contact; -1 = not a list, else the nodes taken from it
    int importNodeList(const QByteArray &data);

    int contacts() const;                                      // routers in the table
    QList<Contact> indexNodes() const;                         // connected ones
    bool canStore() const;

    struct Result { QList<Contact> closest; int stored = 0, refused = 0; bool anyResponsible = false; };
    // One lookup carrying a request. each = every answer of a responsible node.
    using Each = std::function<void(const KadAnswerMsg &a, QuicConn *from)>;
    using Done = std::function<void(const Result &r)>;
    void lookup(const KadRequestMsg &op, const Each &each, const Done &done);

    void answer(Exchange *x, QuicConn *c, const KadRequestMsg &m);
    void onSession(QuicConn *c, const HelloMsg &h);
    void ownAddressChanged();
    PeerAddr proberFor(const QByteArray &asker) const;         // a router for somebody's reach test
    RecordStore *records() { return m_store.get(); }
signals:
    void changed();
private:
    friend class Lookup;
    struct Entry { Contact c; int fails = 0; qint64 verified = 0, failedAt = 0; bool dialledIn = false; };
    QByteArray ownRouting() const;
    QByteArray routing(const Contact &c) const { return routingId(c.id, c.ep, m_node->named()); }
    void insert(const Contact &c, bool dialledIn);
    void failed(const QByteArray &id);
    void worked(const QByteArray &id);
    QList<Contact> closest(const QByteArray &target, int n) const;
    void maintain();
    void firstContact();
    Node *m_node;
    QList<Entry> m_table;
    QList<Contact> m_seeds, m_kept;
    QHash<QByteArray, qint64> m_removedHosts;                  // host -> until: no other node ID from there
    QHash<QByteArray, QByteArray> m_removedIds;
    std::unique_ptr<RecordStore> m_store;
    QHash<QByteArray, QList<qint64>> m_requests;
    QTimer m_timer;
    QString m_file;
    qint64 m_nextSelf = 0, m_nextSeeds = 0, m_nextSave = 0;
    int m_selfLookups = 0;
    bool m_running = false;
};

// The walk of 10.4
class Lookup : public QObject {
    Q_OBJECT
public:
    Lookup(Kad *k, const KadRequestMsg &op, const Kad::Each &each, const Kad::Done &done);
private:
    enum State { New, Asked, Answered, Failed };
    struct Cand { Contact c; QByteArray dist; State state = New; bool responsible = false, index = false; QList<quint64> results; bool stored = false; };
    void add(const Contact &c, bool index = false);
    QList<int> closestSet() const;
    int nextAllowed(const QList<int> &set, bool onlyCloser) const;
    void step();
    void ask(int i);
    void answered(int i, int type, const QByteArray &body, QuicConn *c);
    void finish();
    Kad *m_kad;
    Node *m_node;
    KadRequestMsg m_op;
    Kad::Each m_each;
    Kad::Done m_done;
    QList<Cand> m_c;
    int m_r, m_m, m_pending = 0;
    bool m_over = false;
};

} // namespace mx::ed3k
