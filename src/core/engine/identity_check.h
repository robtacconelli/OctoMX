// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine: the identity a download started with, and the check of a finished file against it.
//
// A download starts from what the user chose: a search row, a link, a request joined to it. The hashes of that choice
// are the file the user asked for. Hashes of other kinds learned later from a remote party (an answer that names a
// torrent, a hash link, a source that says "it is also ...") are that party's word only: they may bring sources, never
// a judge that replaces the chosen identity. Two rules follow:
//  * a download whose chosen identity can check the data unit by unit (an eD2k hash with its part hashes, a tiger tree
//    root, a BLAKE3 root) keeps that judge: a torrent nobody proved for it is not taken as its judge (unitJudge());
//  * a file finished by a judge that is not the chosen identity (a torrent's pieces) completes only when its bytes
//    have every hash of the chosen identity (mismatched()); the one pass over the file (checkFile()) runs off the
//    window's thread and its hashes go to the library, so the file is not read a second time there.
#pragma once

#include "mx/types.h"

#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QStringList>

#include <atomic>
#include <functional>
#include <memory>

class QThreadPool;

namespace mx::engine {

// The kinds of a file's own bytes in `h`: the torrent that holds it (btih, file index) is no hash of the file
FileHashes fileKinds(const FileHashes &h);

// Whether `h` has a kind that can check a download's data unit by unit as it arrives from any network (the part store's
// units: eD2k part hashes, a tiger tree, BLAKE3)
bool unitJudge(const FileHashes &h);

// The kinds of `wanted` that `got` has with another value ("ed2k", "sha1", ...); a kind `got` lacks is named too
// (the file was not checked for it)
QStringList mismatched(const FileHashes &wanted, const FileHashes &got);

struct FileCheck {
    bool ok = false;               // the file was read whole
    QString error;                 // why not
    FileHashes hashes;             // ed2k, aich, sha1, tth, sha256, md5 (and blake3 when asked)
    QList<QByteArray> ed2kParts;
    QList<QByteArray> aichParts;
};

// Hashes the file at `path` on a thread of `pool` and calls `done` on the main thread, where ctx lives (not when ctx is
// gone or `cancel` was set). BLAKE3 only when `blake3`.
void checkFile(QThreadPool *pool, QObject *ctx, const QString &path, bool blake3, std::shared_ptr<std::atomic<bool>> cancel,
               std::function<void(const FileCheck &)> done);

} // namespace mx::engine
