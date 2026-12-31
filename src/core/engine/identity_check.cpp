// SPDX-License-Identifier: GPL-3.0-or-later
#include "identity_check.h"

#include "io_queue.h"
#include "mxhash/multi_hasher.h"

#include <QtCore/QThreadPool>

namespace mx::engine {

FileHashes fileKinds(const FileHashes &h)
{
    FileHashes k = h;
    k.btih.clear();
    k.btFileIndex = -1;
    return k;
}

bool unitJudge(const FileHashes &h)
{
    return h.ed2k.size() == 16 || h.tth.size() == 24 || h.blake3.size() == 32;
}

QStringList mismatched(const FileHashes &wanted, const FileHashes &got)
{
    QStringList out;
    auto cmp = [&out](const QByteArray &w, const QByteArray &g, const char *n) {
        if (!w.isEmpty() && w != g) out << QLatin1String(n);
    };
    cmp(wanted.ed2k, got.ed2k, "ed2k");
    cmp(wanted.sha1, got.sha1, "sha1");
    cmp(wanted.tth, got.tth, "tth");
    cmp(wanted.aich, got.aich, "aich");
    cmp(wanted.sha256, got.sha256, "sha256");
    cmp(wanted.md5, got.md5, "md5");
    cmp(wanted.blake3, got.blake3, "blake3");
    return out;
}

void checkFile(QThreadPool *pool, QObject *ctx, const QString &path, bool blake3, std::shared_ptr<std::atomic<bool>> cancel,
               std::function<void(const FileCheck &)> done)
{
    // [libgo-618] the caller is not waited for at its end: the task holds a guard made here, never the raw pointer
    const QPointer<QObject> guard(ctx);
    auto job = [guard, path, blake3, cancel, done = std::move(done)] {
        auto r = std::make_shared<FileCheck>();
        hash::MultiHasher h(hash::MultiHasher::Default | hash::MultiHasher::Md5 | (blake3 ? int(hash::MultiHasher::Blake) : 0));
        r->ok = hash::MultiHasher::hashFile(path, h, cancel.get(), {}, &r->error);
        if (r->ok) {
            r->hashes = h.hashes();
            r->ed2kParts = h.ed2kPartHashes();
            r->aichParts = h.aichPartHashes();
        }
        if (*cancel) return;
        IoQueue::postGuarded(guard, [r, cancel, done] {
            if (!*cancel) done(*r);
        });
    };
    if (pool) pool->start(job);
    else QThreadPool::globalInstance()->start(job);
}

} // namespace mx::engine
