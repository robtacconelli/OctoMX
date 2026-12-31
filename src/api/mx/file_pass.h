// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: [onepass-618] One read per shared file (docs/designs/one-pass-hashing.md).
//
// The library reads a shared file once. In that read it also computes what the networks need of the file beyond its
// hashes: BitTorrent v1 piece hashes (a library seed's torrent, bt/seedLibrary) and ed3k's BLAKE3 values of every
// 256 KiB block (its tree). Right after the file it hands them over (PUSH): the network writes what it keeps (a
// .torrent and its record, a tree file and its roots line) and keeps nothing else of them. Nothing of this goes into
// the library's database, nothing piles up in memory.
//
// Files the library does not read now (hashed by 6.17 or earlier, or a network switched on later) are asked for by the
// network (LibraryAccess::askFilePass): ONE catch-up read per file, for every network that asked, as one background
// reader of the library's gate behind the library's own pass. A network reads a library file itself only when the
// library says it will not (askFilePass false: no library, a file it does not share, tests without a library).
//
// Threads: every call here is on the main thread (the thread of the library and of the plugins' objects). A sink
// does no read of the file and no long work there: making a .torrent from the pieces, writing a tree file of 32 bytes
// per 256 KiB, a line, a record: as today's onSeedHashed() and ShareIndex::next()'s end do on that thread.
#pragma once

#include "mx/types.h"

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QString>

namespace mx {

struct FilePass {
    enum Kind : int {
        BtPieces = 0x1,     // BitTorrent v1 pieces of the file as one torrent of one file (libtorrent's automatic size)
        Ed3kValues = 0x2,   // ed3k: the root, and above 256 KiB the value of every 256 KiB block
    };

    QString path;           // as the library spells it (Library::normPathOf); the file that was read
    QString canonPath;      // QFileInfo(path).canonicalFilePath() looked up on the reading thread; empty: not known
    qint64 size = -1;       // as read: the same before and after the read
    qint64 mtimeMs = -1;    // as read: the same before and after the read (ms since the epoch)
    FileHashes hashes;      // the library's hashes of this file (eD2k, AICH, SHA-1, TTH, SHA-256), of this read or,
                            // for a catch-up read, of the library's record of the file at this size and time
    int kinds = 0;          // what is filled in below (Kind bits)
    int asked = 0;          // what networks asked for with askFilePass and is NOT filled in (the read failed: the file
                            // changed, went, left the shares, the network wants it no more): 0 when all of it came.
                            // A network may ask again (with its next list), as after a failed read of its own
    bool catchUp = false;   // a catch-up read (asked), not the library's own pass
    quint64 listsBefore = 0;   // r3: the number of the library's last list made before this was handed over (0: not
                               // numbered); a list made after it that lacks the file means the file is not shared

    // BtPieces
    qint64 pieceLength = 0;         // hash::btAutoPieceLength(size)
    QList<QByteArray> pieces;       // the 20-byte SHA-1 of every piece, the last one shorter; ceil(size / pieceLength)

    // Ed3kValues
    QByteArray ed3kRoot;            // 32 bytes: the BLAKE3 of the whole file (for a file of one block it is that
                                    // block's; above, the root of the tree over blockValues: the same value)
    QByteArray blockValues;         // size > 256 KiB: 32 bytes per 256 KiB block, hash::Blake3::subtreeCv(block,
                                    // offset / 1024), as ShareIndex::next() makes them; size <= 256 KiB: empty
};

// A network plugin that takes what the library's read gives implements this beside NetworkPlugin; the core finds it
// with dynamic_cast (as LibrarySeedsSink) and leaves out a network switched off for the file's folder (FolderNets).
class FilePassSink {
public:
    virtual ~FilePassSink() = default;
    // What this network wants of a file the library reads now (Kind bits), whatever the folder: 0 = nothing (its
    // feature is off, it is not running, a hidden side). Asked on the main thread when a read is about to begin and
    // when it is handed over; cheap: no disk, no wait.
    virtual int filePassWants() const = 0;
    // Right after a read. Only the kinds this network wanted (and pass.asked for what it asked and did not get). The
    // network takes what it needs now and keeps nothing more of the pass.
    virtual void takeFilePass(const FilePass &pass) = 0;
    // r3: the number of the library's list this network is given next (FilePass::listsBefore), told right before it;
    // also when the list is the same as its last one: true asks for it all the same (it judges something by it)
    virtual bool takeListNumber(quint64 number) { (void)number; return false; }
};

} // namespace mx
