// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX core: [onepass-618] see one_pass.h
#include "core/one_pass.h"

#include "core/log.h"
#include "mx/background.h"
#include "mx/log_text.h"
#include "mxhash/bt_pieces.h"
#include "mxhash/multi_hasher.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QPointer>
#include <QtCore/QScopeGuard>

namespace mx {

namespace {
constexpr qint64 kBlock = 2 * 1024 * 1024;   // as the library reads the shares
constexpr qint64 kEd3kBlock = 256 * 1024;
} // namespace

OnePass::OnePass(std::shared_ptr<HashGate> gate, Current current, Out out, QObject *parent)
    : QObject(parent), m_gate(std::move(gate)), m_current(std::move(current)), m_out(std::move(out))
{
    m_pool.setMaxThreadCount(1);   // one file at a time
}

OnePass::~OnePass()
{
    stop(3000);
}

int OnePass::hasherKinds(int passKinds)
{
    return ((passKinds & FilePass::BtPieces) ? int(hash::MultiHasher::BtPieces) : 0)
         | ((passKinds & FilePass::Ed3kValues) ? int(hash::MultiHasher::Ed3kBlocks) : 0);
}

qint64 OnePass::pieceLength(qint64 size)
{
    return hash::btAutoPieceLength(size);
}

void OnePass::fill(FilePass *pass, const hash::MultiHasher &h, int passKinds)
{
    pass->kinds = 0;
    if ((passKinds & FilePass::BtPieces) && (h.kinds() & hash::MultiHasher::BtPieces)) {
        pass->pieceLength = pieceLength(pass->size);
        pass->pieces = h.btPieces();
        const qint64 want = pass->size > 0 ? (pass->size + pass->pieceLength - 1) / pass->pieceLength : 0;
        if (pass->size > 0 && pass->pieces.size() == want) pass->kinds |= FilePass::BtPieces;
        else pass->pieces.clear();
    }
    if ((passKinds & FilePass::Ed3kValues) && (h.kinds() & hash::MultiHasher::Ed3kBlocks)) {
        pass->ed3kRoot = h.ed3kRoot();
        pass->blockValues = h.ed3kBlockValues();
        const qint64 blocks = pass->size > kEd3kBlock ? (pass->size + kEd3kBlock - 1) / kEd3kBlock : 0;
        if (pass->size > 0 && pass->ed3kRoot.size() == 32 && pass->blockValues.size() == blocks * 32)
            pass->kinds |= FilePass::Ed3kValues;
        else {
            pass->ed3kRoot.clear();
            pass->blockValues.clear();
        }
    }
}

bool OnePass::ask(const SharedFile &f, int kinds)
{
    if (m_stopped || f.path.isEmpty() || !kinds) return false;
    ++m_askCount;
    // read now with what it asks (every kind wanted is read at once): the pass of this read answers it
    if (m_busy && f.path == m_reading && !(kinds & ~m_readingKinds)) return true;
    auto it = m_asks.find(f.path);
    if (it != m_asks.end()) {
        it->kinds |= kinds;
        it->file = f;
        return true;
    }
    m_asks.insert(f.path, Ask{f, kinds});
    m_order << f.path;
    if (!m_nextPosted) {   // after the whole list asked
        m_nextPosted = true;
        QMetaObject::invokeMethod(this, [this] {
            m_nextPosted = false;
            next();
        }, Qt::QueuedConnection);
    }
    return true;
}

void OnePass::handOver(FilePass pass)
{
    if (pass.kinds) {
        const auto it = m_asks.find(pass.path);
        if (it != m_asks.end()) {   // answered by this read (its place in m_order is skipped by next())
            it->kinds &= ~pass.kinds;
            if (!it->kinds) m_asks.erase(it);
        }
    }
    if ((pass.kinds || pass.asked) && m_out) m_out(pass);
}

void OnePass::next()
{
    while (!m_busy && !m_stopped && !m_order.isEmpty()) {
        const QString path = m_order.takeFirst();
        const auto it = m_asks.find(path);
        if (it == m_asks.end()) continue;   // answered meanwhile (the library's own read of it)
        const Ask a = it.value();
        m_asks.erase(it);
        // every kind a network wants of it now, not only those asked: an ask that comes later for this file (one network's
        // list reaches it after another's) is answered by this same read, never by a second one
        const int wants = wantsFor(path);
        const int kinds = (a.kinds & wants) ? wants : 0;
        SharedFile now;
        if (!kinds || !m_current || !m_current(path, &now) || !now.hashed || now.size <= 0 || now.size != a.file.size
            || now.hashes.ed2k != a.file.hashes.ed2k) {
            // not the file that was asked for any more, or nobody wants it now: answered without a read (the network
            // asks again with its next list when it still needs it)
            FilePass p;
            p.path = path;
            p.size = a.file.size;
            p.mtimeMs = a.file.mtime.isValid() ? a.file.mtime.toMSecsSinceEpoch() : -1;
            p.hashes = a.file.hashes;
            p.asked = a.kinds;   // (what it asked: nothing was read)
            p.catchUp = true;
            startRun();
            ++m_run.dropped;
            handOver(p);
            continue;
        }
        startRun();
        m_busy = true;
        m_reading = path;
        m_readingKinds = kinds;
        ++m_reads;
        FilePass base;
        base.path = path;
        base.size = now.size;
        base.mtimeMs = now.mtime.isValid() ? now.mtime.toMSecsSinceEpoch() : -1;
        base.hashes = now.hashes;
        base.catchUp = true;
        const QPointer<OnePass> self(this);
        m_pool.start([self, base, kinds, gate = m_gate, job = m_job, cancel = m_cancel] {
            background::lowerThread(background::Level::Idle);
            const auto turn = qScopeGuard([gate, job] { if (gate) gate->fileDone(*job); });   // the next long read's turn
            Result r;
            r.pass = base;
            r.error = QStringLiteral("cancelled");
            const QString path = base.path;
            auto post = [&] {
                if (cancel->load()) return;
                QMetaObject::invokeMethod(qApp, [self, r, kinds] { if (self) self->took(r, kinds); }, Qt::QueuedConnection);
            };
            if (gate) gate->onFile(*job, path);
            if (gate && gate->mustWait(*job) && !gate->wait(*job)) return post();
            background::Reader in(kBlock);
            // r3: renamed by OctoMX while held (HashGate::pathOf): the same file under its new name, as the library's read
            const auto nowPath = [&] { return gate ? gate->pathOf(*job) : path; };
            const auto openAt = [&](qint64 at) {
                for (;;) {
                    if (gate && gate->mustWait(*job) && !gate->wait(*job)) return false;
                    const QString p = nowPath();
                    if (in.open(p, at)) {
                        if (nowPath() == p) return true;
                        in.close();
                        continue;
                    }
                    if (!in.held()) {
                        r.error = in.errorString();
                        return false;
                    }
                }
            };
            const QFileInfo before(nowPath());
            if (!before.isFile() || before.size() != base.size || before.lastModified().toMSecsSinceEpoch() != base.mtimeMs) {
                r.error = QStringLiteral("changed since the library read it");
                return post();
            }
            hash::MultiHasher h(hasherKinds(kinds), (kinds & FilePass::BtPieces) ? pieceLength(base.size) : 0);
            QByteArray buf(kBlock, Qt::Uninitialized);
            QElapsedTimer clock;
            if (!openAt(0)) return post();
            r.read = true;
            clock.start();
            for (;;) {
                if (cancel->load()) return;
                if (gate && gate->mustWait(*job)) {   // paused, or a rename holds it: the file is not held open meanwhile
                    const qint64 at = in.offset();
                    in.close();
                    if (!openAt(at)) return post();
                    clock.start();
                }
                const qint64 n = in.read(buf.data());
                const qint64 readUs = clock.nsecsElapsed() / 1000;
                if (n < 0) {
                    r.error = in.errorString();
                    return post();
                }
                if (n == 0) break;
                h.update(buf.constData(), n);
                if (gate && !gate->pace(*job, n, clock.nsecsElapsed() / 1000, readUs)) return post();
                clock.start();
            }
            in.close();
            h.finish();
            r.pass.path = nowPath();
            const QFileInfo after(r.pass.path);
            if (h.bytesHashed() != base.size || after.size() != base.size
                || after.lastModified().toMSecsSinceEpoch() != base.mtimeMs) {
                r.error = QStringLiteral("file changed while hashing");
                return post();
            }
            r.pass.canonPath = after.canonicalFilePath();
            fill(&r.pass, h, kinds);
            r.ok = (r.pass.kinds & kinds) == kinds;
            r.error.clear();
            post();
        });
    }
    endRunIfIdle();
}

void OnePass::took(const Result &r, int kinds)
{
    m_busy = false;
    m_reading.clear();
    m_readingKinds = 0;
    FilePass p = r.pass;
    p.asked = kinds & ~p.kinds;
    if (r.read) m_run.bytes += r.ok ? p.size : 0;
    if (r.ok) {
        ++m_run.files;
        if (p.kinds & FilePass::BtPieces) ++m_run.pieces;
        if (p.kinds & FilePass::Ed3kValues) ++m_run.trees;
    } else {
        ++m_run.failed;
        qCInfo(lcLibrary) << "catch-up read of" << userText(p.path) << "failed:" << r.error;
    }
    if (!m_stopped) handOver(p);
    next();
}

void OnePass::startRun()
{
    if (m_run.on) return;
    m_run = Run();
    m_run.on = true;
    m_run.startedMs = QDateTime::currentMSecsSinceEpoch();
}

void OnePass::endRunIfIdle()
{
    if (m_busy || !m_order.isEmpty() || !m_run.on) return;
    const qint64 ms = QDateTime::currentMSecsSinceEpoch() - m_run.startedMs;
    qCInfo(lcLibrary).noquote() << QStringLiteral("catch-up read of shared files for torrents and ed3k trees: %1 files read "
                                                  "once (%2 MB; %3 torrents, %4 trees), %5 failed, %6 answered without a "
                                                  "read, in %7 s")
                                       .arg(QString::number(m_run.files), QString::number(m_run.bytes / (1024 * 1024)),
                                            QString::number(m_run.pieces), QString::number(m_run.trees),
                                            QString::number(m_run.failed), QString::number(m_run.dropped),
                                            QString::number(ms / 1000));
    m_run = Run();
}

void OnePass::stop(int waitMs)
{
    if (m_stopped) return;
    m_stopped = true;
    *m_cancel = true;
    if (m_gate) m_gate->cancel(*m_job);
    m_order.clear();
    m_asks.clear();
    m_pool.clear();
    m_pool.waitForDone(waitMs);
}

} // namespace mx
