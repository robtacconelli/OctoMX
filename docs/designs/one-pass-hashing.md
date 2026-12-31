# One read per shared file (one-pass hashing)

Status: built for 6.18 (onepass-618, the owner's decision; issues 78 and 79). As built, one change to section 3: the
networks ask for the catch-up (LibraryAccess::askFilePass), because only they know which files have a tree or a torrent
(keyed by content: size and SHA-1, so a moved file is never read again); the catch-up then computes every kind a network
wants of the file in its one read. Interface: src/api/mx/file_pass.h; the catch-up: src/core/one_pass.{h,cpp}.

## The problem

A fresh install that shares a big library, with "Also seed shared library files as torrents" (bt/seedLibrary) and
ed3k on, reads every shared file three times before everything is published:

1. the library's hashing (`Library::hashNow`, `hash::MultiHasher::Default`: eD2k, AICH, SHA-1, TTH, SHA-256);
2. the torrent of a library seed (`BtPlugin::startSeed`: the SHA-1 of every piece);
3. ed3k's BLAKE3 tree (`ShareIndex::next`: a chaining value per 256 KiB block).

All three use `mx::background::Reader` (the disk cache is left alone) and the library's `HashGate`. Since pub-618 the
second and third take turns by file. For 1,210 files of about a gigabyte each that is 3.6 TB read for 1.2 TB of files.
In issue 79, the torrents came at one file per ~17 s after a library pass of about 7 hours.

## The design

### 1. The library computes what is switched on, in its one pass

- **BitTorrent v1 piece hashes**, when bt/seedLibrary is on and the file's folder is on for BitTorrent.
  `MultiHasher` already has the kind `BtPieces` (with a piece length).
- **ed3k's 256 KiB chaining values**, when ed3k is on. This is a new `MultiHasher` kind built on
  `hash::Blake3::subtreeCv`, exactly as `ShareIndex::next` computes them; the root comes from the tree.
- Nothing more for a user who uses neither. The cost is zero there.

**The piece size is known before the pass.** It depends only on the file's size, by libtorrent's own rule
(`create_torrent.cpp`, piece_size 0 = automatic). This is what `lt::create_torrent(files, 0, v1_only)` gives today:

| total size up to (bytes) | piece size |
|---|---|
| 2,684,355 | 16 KiB |
| 10,737,418 | 32 KiB |
| 42,949,673 | 64 KiB |
| 171,798,692 | 128 KiB |
| 687,194,767 | 256 KiB |
| 2,748,779,069 | 512 KiB |
| 10,995,116,278 | 1 MiB |
| 43,980,465,111 | 2 MiB |
| 175,921,860,444 | 4 MiB |
| 703,687,441,777 | 8 MiB |
| more | 16 MiB |

A 1 GiB file gives 512 KiB pieces: 2,048 × 20 bytes = 40 KB of piece hashes. The rule goes into mxhash
(`hash::btAutoPieceLength(size)`). A row in tests/bt compares it with `lt::create_torrent` across sizes on both sides of
every step, so a libtorrent update that changes the rule is noticed.

v1 only, as the library seeds are today. Hybrid v2 would need a SHA-256 Merkle tree per 16 KiB block: possible later,
not part of this design.

### 2. Push, do not keep

Right after each file, the library hands its result to the plugins on the main thread (an extension of the plugin
interface: the shared file, its size and time as read, the piece length and pieces, the chaining values).

- **BitTorrent** makes the `.torrent` without a read: `lt::create_torrent` with `set_hash` for every piece. It has the
  same name, piece length, pieces and length, so the info-hash is the same as a torrent made by reading, and existing
  seeds are not made again. It writes the record, `.torrent` and resume data as today. The library has already
  checked size and time before and after its read, as `startSeed` does.
- **ed3k** writes its tree file (profile/ed3k/trees) and roots.txt line as `ShareIndex::next` does after its read.

Nothing new goes into the database, and nothing piles up in memory. Keeping them for this library would hold about
48 MB of piece hashes and about 155 MB of chaining values (32 bytes per 256 KiB), which is why pushing is required. The
torrent of a pushed file no longer waits for the library to finish its other files.

### 3. The catch-up pass

Some files need pieces or a tree that the library's pass did not compute:

- libraries hashed by 6.17 or earlier (the library's hashes are cached by path, size and time and are not read again);
- a setting switched on later (bt/seedLibrary, ed3k, a folder switched on for BitTorrent).

For these, **one** combined "last" job in core reads each such file once and computes both the torrent pieces and the
BLAKE3 values, feeding both plugins. That is one read instead of two. A setting switched on later costs one read of the
files it concerns, as accepted.

The plugins' own readers (`startSeed`'s worker, `ShareIndex::next`) stay for files the library does not cover (a
user's own "seed this file", tests) and as the fallback.

## CPU

SHA-1 runs at about 1 GB/s, BLAKE3 at 2 to 4 GB/s with SIMD. Today's pass runs MD4, AICH, SHA-1, Tiger and SHA-256 and is
dominated by Tiger and SHA-256. The two additions cost about 20 to 30 % more CPU in the pass, which is usually limited by
the disk. Nothing is added for users with neither feature on.

## Hours and risk

| part | hours |
|---|---|
| `MultiHasher` kind for the chaining values, the piece-size rule, their rows | 3 |
| the library choosing its kinds from the settings, the result handed to the plugins (interface extension) | 6 |
| BitTorrent: a library seed from given pieces | 3 |
| ed3k: a tree from given values | 2 |
| the combined catch-up pass | 5 |
| rows: one Reader pass per file counted; a torrent identical to a read one; a tree identical | 5 |
| **total** | **about 3 days** |

Risk: medium.

- It touches the library and engine plumbing that other work changes at the same time.
- The info-hash must stay byte for byte the same; a row compares a pushed torrent with one made by reading.
- The order of library, BitTorrent and ed3k work changes: torrents and trees no longer wait for the whole library.
