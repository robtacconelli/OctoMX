// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX core: [onepass-618] one read per shared file (mx/file_pass.h, docs/designs/one-pass-hashing.md).
//
// What the library's own read of a file gives the networks beyond its hashes (fill()), and the catch-up: files the
// networks ask for (LibraryAccess::askFilePass) because the library's pass did not compute what they need (a library
// hashed by 6.17 or earlier, a network or a folder switched on later). ONE read per asked file for every network that
// asked, a file at a time, as one of the background readers of the library's gate (a `last` job: it waits until the
// library has read all of its own, and takes turns by file with the networks' own readers). Every ask is answered by
// exactly one pass (with what was asked, or with pass.asked when the read failed), unless the program ends.
// Main thread, except the reading itself (one thread of its own, at idle priority).
#pragma once

#include "mx/file_pass.h"
#include "mx/hash_gate.h"

#include <QtCore/QHash>
#include <QtCore/QObject>
#include <QtCore/QStringList>
#include <QtCore/QThreadPool>

#include <atomic>
#include <functional>
#include <memory>

namespace mx {

namespace hash { class MultiHasher; }

class OnePass : public QObject {
    Q_OBJECT
public:
    using Wants = std::function<int(const QString &path)>;                       // kinds the networks want of it now
    using Current = std::function<bool(const QString &path, SharedFile *out)>;   // the library's shared file there now
    using Out = std::function<void(const FilePass &pass)>;                       // hands a pass to the networks

    OnePass(std::shared_ptr<HashGate> gate, Current current, Out out, QObject *parent = nullptr);
    ~OnePass() override;

    void setWants(Wants wants) { m_wants = std::move(wants); }
    int wantsFor(const QString &path) const { return m_wants ? m_wants(path) : 0; }

    // MultiHasher kinds for FilePass kinds, and the piece length of a file of `size` bytes
    static int hasherKinds(int passKinds);
    static qint64 pieceLength(qint64 size);
    // pass->kinds and what they carry, from a finished hasher that computed hasherKinds(passKinds)
    static void fill(FilePass *pass, const hash::MultiHasher &h, int passKinds);

    // LibraryAccess::askFilePass: f as the library listed it. False when stopped
    bool ask(const SharedFile &f, int kinds);
    // A pass of a read (main thread): what it carries answers the asks of that file; then to the networks
    void handOver(FilePass pass);
    void stop(int waitMs);
    bool idle() const { return !m_busy && m_order.isEmpty(); }

    // tests
    int askCount() const { return m_askCount; }
    int reads() const { return m_reads; }          // whole reads of the catch-up begun
    int queued() const { return int(m_order.size()); }

private:
    struct Ask {
        SharedFile file;
        int kinds = 0;
    };
    struct Result {
        FilePass pass;
        bool ok = false;
        bool read = false;      // the file was opened and read (bytes counted)
        QString error;
    };
    void next();
    void took(const Result &r, int kinds);
    void startRun();
    void endRunIfIdle();

    std::shared_ptr<HashGate> m_gate;
    std::shared_ptr<HashGate::Job> m_job = std::make_shared<HashGate::Job>(true);
    Current m_current;
    Out m_out;
    Wants m_wants;
    QHash<QString, Ask> m_asks;       // by the library's path
    QStringList m_order;              // asked first, read first
    QString m_reading;                // the path read now
    int m_readingKinds = 0;           // ... and what it computes
    bool m_busy = false;
    bool m_nextPosted = false;
    bool m_stopped = false;
    std::shared_ptr<std::atomic<bool>> m_cancel = std::make_shared<std::atomic<bool>>(false);
    QThreadPool m_pool;
    int m_askCount = 0;
    int m_reads = 0;
    // this run (from the first read after an idle moment to the queue's end), for its log line
    struct Run {
        bool on = false;
        int files = 0, failed = 0, dropped = 0, pieces = 0, trees = 0;
        qint64 bytes = 0;
        qint64 startedMs = 0;
    } m_run;
};

} // namespace mx
