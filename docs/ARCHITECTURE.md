# OctoMX: architecture (authoritative; owner: coordinator)

One process, C++17 + Qt 6. The UI is a faithful WinMX 3.53 look-alike; underneath, several
networks are searched at once and a single download can pull bytes from several of them.

```
              ┌────────────── src/ui (mxui) ───────────────┐      Qt Widgets, classic WinMX look.
              │ MainWindow, pages, dialogs, models, style  │      Knows ONLY mx/services.h
              └───────────────────┬────────────────────────┘
                                  │ mx::Core facade  (src/api/mx/services.h)
        ┌─────────────────────────┴───────────────────────────┐
        │ src/mock (mxmock): canned data      src/core (mxcore): the real thing
        │   --demo, UI screenshots            Settings · Database · Library+Hasher
        └─────────────────────────────────    SearchManager · DownloadEngine · UploadTracker
                                              NetworkManager · Chat/User/Bandwidth services
                                                    │ mx::NetworkPlugin / RangeSource /
                                                    │ TorrentBackend / ChatBackend (mx/plugin.h)
     ┌───────────┬───────────┬───────────┬─────────┴──┬────────────┬───────────┐
     net/bt      net/ed2k    net/gnutella net/http     net/overlay  net/web
     libtorrent  eD2k + Kad  Gnutella 0.6 HTTP ranges  our peers:   torrent index
     (BT + DHT)  (2 plugins) leaf         web seeds    chat, browse search (rats
                                                       hash links   network, web APIs,
                                                                    local DHT index)
```

## Modules, targets, owners

| dir | target | links | purpose |
|---|---|---|---|
| `src/api` | `mxapi` | Qt6::Core | contract: `mx/types.h`, `mx/services.h`, `mx/plugin.h` (coordinator-owned, additive only) |
| `src/core` | `mxcore` | mxapi, Qt Core/Network/Sql/Concurrent | real `mx::Core` (`createRealCore`) |
| `src/mock` | `mxmock` | mxapi | `createMockCore`, deterministic demo data resembling the reference screenshots |
| `src/net/bt` | `mxnet_bt` | mxapi, libtorrent | `mx::createBitTorrentPlugin()`, NetworkPlugin + TorrentBackend |
| `src/net/ed2k` | `mxnet_ed2k` | mxapi, Qt Network | `mx::createEd2kPlugins()` → {ED2K plugin, Kad plugin} |
| `src/net/gnutella` | `mxnet_gnutella` | mxapi, Qt Network | `mx::createGnutellaPlugin()` |
| `src/net/soulseek` | `mxnet_soulseek` | mxapi, Qt Network | `mx::createSoulseekPlugin()`, also private messages (a ChatBackend without rooms) |
| `src/net/ed3k` | `mxnet_ed3k` | mxapi, mxhash, OpenSSL | `mx::createEd3kPlugin()`, the experimental ed3k network (draft version in `ed3k_version.h`) |
| `src/net/http` | `mxnet_http` | mxapi, Qt Network | `mx::createHttpPlugin()`, RangeSource for http(s) URLs |
| `src/net/overlay` | `mxnet_overlay` | mxapi, ... | `mx::createOverlayPlugin()`, NetworkPlugin + ChatBackend |
| `src/net/web` | `mxnet_web` | mxapi, Qt Network | `mx::createWebSearchPlugin()`, search-only |
| `src/ui` | `mxui` | mxapi, Qt Widgets | everything visible |
| `src/app` | `octomx` (exe) | all of the above | `main.cpp`: args, single instance, composition |

Each plugin module exposes exactly one small public header `src/net/<name>/<name>_plugin.h` with
its factory function; everything else is private to the module. The top-level `CMakeLists.txt`
auto-adds any module directory that has a `CMakeLists.txt`; `src/app` checks `if(TARGET mxnet_x)`
and defines `MX_HAVE_X` so the app builds with whatever subset exists.

Tests: `tests/<module>/CMakeLists.txt` (Qt Test, registered with `add_test`). Build dir of your own.

## Command line (src/app)

```
octomx [--profile <dir>] [--demo] [--page <networks|shared|chat|search|hotlist|transfers|bandwidth>]
       [--size WxH] [--screenshot <out.png>] [--screenshot-delay <ms>] [--script <file>]
       [--minimized] [<magnet:|ed2k://|http(s)://|file.torrent> ...]
```
* `--profile`: where all state lives (default: `QStandardPaths::AppDataLocation`, i.e.
  `%APPDATA%/OctoMX` / `~/.local/share/OctoMX`; if a `portable.txt` sits next to the executable,
  use `<exe dir>/profile`). Tests always pass `--profile`. When `.../OctoMX` does not exist and an
  old `%APPDATA%/WinMX` / `~/.local/share/WinMX` with a `settings.json` does (the legacy profile
  folder of copies installed before 5.0), that old folder is used as it is, every start; it is
  never moved or copied.
* `--demo`: use the mock core (no network at all).
* `--screenshot`: show the window, wait for the delay (default 800 ms), `grab()` the main
  window (and any open dialog: save as `<name>.<dialog>.png`), exit 0.
* `--script`: simple UI automation for tests/screenshots (one command per line; see the UI
  module's README for the verbs: `page search`, `type ...`, `click <objectName>`, `wait 500`,
  `shot out.png`, `menu ...`, `quit`).
* URIs given on the command line (or forwarded from a second instance, or via OS file/URL
  association) start downloads.

## Profile directory layout

```
<profile>/settings.json        all settings (see src/core settings schema)
<profile>/octomx.db            SQLite: transfers, sources, library index + hashes, hash links,
                               hotlist, ignore list, search history, chat favourites, stats
                               (an existing winmx.db, the legacy name, keeps being used under
                               that name)
<profile>/bt/                  libtorrent session state, DHT nodes, .fastresume + .torrent per torrent
<profile>/ed2k/                server.met-like list, nodes.dat (Kad contacts), user hash, known files
<profile>/gnutella/            host cache
<profile>/ed3k/                identity key, known nodes, BLAKE3 trees of shared files
<profile>/overlay/             identity keypair, known peers
<profile>/web/                 local torrent index (FTS)
<profile>/incomplete/          part files of non-torrent downloads (+ .part.met-like state in db)
<profile>/logs/                rotating log (logs/octomx.log, octomx.1.log ...)
<profile>/data-without-transfer.json  [ghost-618] what the guard blocked in the last 7 days (time, network,
                               kind; at most 200 entries): the problem report's counts
```
Default incoming directory: `<Downloads>/OctoMX` (setting `transfers/incomingDir`); for a user who
already has the legacy default `<Downloads>/WinMX` (copies installed before 5.0), that folder
stays the default.
Everything a user would expect to "remember" must survive a restart and a crash (write state
incrementally; fast-resume data at least every 60 s and on shutdown).

## Search

`SearchManager` (core) fans a `SearchQuery` out to every enabled plugin with `CanSearch`, merges
the hits, and emits `hitsChanged`. Merge rule (`SearchMerger`, src/core/search_merge.h), two hits are
the same file when:
1. `a.hashes.matches(b.hashes)` (some hash kind equal, none conflicting); two hits of the same whole
   torrent are one row even when indexes disagree about it being a folder (the known file count or
   list decides), or
2. [merge-1] no shared hash kind and `SearchMerger::sameFile()`: exactly the same byte size
   (>= `search/minCandidateSize`, 1 MiB), the same non-empty extension and `sameName()` (lower-case words
   of letters and digits, two characters or more, the extension word not counted: at least 60 % of the
   shorter name's words occur in the other; names without such words must be equal) → *candidate*
   (kept as merged sources flagged `SearchSource::extra["candidate"]=true` with their own hashes in
   `extra["hashes"]`; checked block by block when downloading). This holds for every pair of networks
   in both directions (eD2k, Kad, Gnutella, the overlay, HTTP, torrents). A torrent counts as one file
   when its list has one real entry (pad files ignored), when an index reported one file, or when
   nothing says it has several and its name has an extension, also as a trailing word
   (`Sintel 2010 720p mkv`: indexes lose the dots). A later hit whose hash matches a candidate's (the
   same torrent from an index with a rounded size) joins that row as a candidate.
3. [merge-1] inner files: a folder torrent with a known file list whose inner file is `sameFile()` as a
   plain-file row becomes a source of that row (derived, `extra["innerOf"]`, `["insideBundle"]`,
   `["bundlePath"]`, `["btFileIndex"]`, magnet `so=`); the folder row stays and lists those files in
   `SearchHit::innerMatches` (with that row's sources, so downloading the folder uses them for that
   file). A folder without a list whose name and size say it may hold a plain row's file gets one
   file-list request (at most 30 per search).
Hits never merge when `conflicts()` is true. A torrent whose file list or count later shows several
files is split out of a row again (`setBundleFiles`, rows rebuilt from the hits they were made of,
keys kept). The merged hit keeps the best metadata (longest name wins ties, any known
duration/bitrate). Peers of a row = the best BitTorrent swarm figure + the sum of the other
networks' sources (the Peers column sorts by it). `search/mergeByNameAndSize = false` restores the
stricter rule (equal normalised names, plain files only, a bundle never meets a non-bundle).
`SearchHit::key` = first available of `ed2k:` / `sha1:` / `btih:<hash>[:idx]` / `size+name`.
Local flags (`matchesIncompleteLocal`, ...) are set from the DB before emitting.

## Downloads: the multi-network engine (core/DownloadEngine)

A **download** is one file, or one torrent *bundle* (multi-file). It has a `FileHashes` identity,
a store, and any number of sources from any network.

Two stores behind one internal interface:
* **TorrentStore**: when a BitTorrent identity is known (`hashes.btih`). libtorrent owns the
  files, picks pieces from its own peers, and verifies every piece. Extra networks help through
  `TorrentBackend::reservePieces()` + `injectPiece()`: the engine reserves a batch of pieces that
  libtorrent is not currently downloading (prefer pieces fully inside the linked file, rarest /
  furthest from libtorrent's own progress), fetches the corresponding byte ranges from
  RangeSources, assembles whole pieces, pre-checks SHA-1 against `pieceHash()` (so a bad source
  is blamed precisely), and injects them. Reservations time out and are returned.
* **PartFileStore**: no torrent known. A sparse file `<incomplete>/<id>.part` with a persisted
  range map. Verification units, in order of preference: eD2k part hashes (9 728 000-byte parts,
  via `hashSetLearned("ed2k-parts")`), TTH leaves, else whole-file hash on completion
  (SHA-1/ed2k recomputed incrementally). A failed unit is re-downloaded and the contributing
  sources are penalised (3 strikes → banned for this download).
  [aich-616] A failed eD2k part of a download with a trusted AICH root is not dropped whole: its unit
  is frozen in the store (`PartStore::freeze`: not fetched, not written), an eD2k source that said that
  root is asked for the part's recovery data (`RangeSource::askAichRecovery`, OP_AICHREQUEST), the data
  is checked against the root (`AichHasher::blocksFromRecoveryData`), the 184 320-byte blocks on disk
  that match their proven hash are held again (`PartStore::reclaim`), the others are fetched again from
  any network, and the part is then checked by its MD4 part hash as before (AICH never marks a part
  verified). Without a trusted root, a source to ask, or data the root proves: the whole part again.
  A part that fails MD4 again after kept blocks (a wrong root keeps wrong blocks) blames none of its
  senders and switches AICH recovery off for the download (`aichOff` in the saved state, with the root
  it holds for); the next attempt is the whole part, judged by MD4 alone.
  If a torrent identity is learned later (hash link), the part file is handed to libtorrent
  (move into place, `addTorrent`, `recheck`) and the download continues as a TorrentStore.
  [i77b-618] Closing a part file never waits on the window's thread. All of a `PartStore`'s file work
  runs on its serial I/O queue. `close()` and `removeFile()` stop the store taking new work at once and
  queue the closing behind the task that runs. A store that is let go of (`PartStore::Ptr` is a
  `unique_ptr` whose deleter is `PartStore::retire()`) gets no more signals, finishes its queue on
  the I/O side and is freed after. The **path gate** gives each store of one part file a ticket in the
  order the stores were made. A newer store runs nothing, not even its open, before every earlier store
  has finished its last task. `afterPathFree(path)` runs code on the window's thread once the stores
  there now are done; the delete of a removal, a restart's stamps and delete, a deferred rename use it.
  When a store leaves, its waiters run first and the next store is let run after them. A store is in
  the gate of its path as spelled at once, and in the gate of its canonical path (the folder without
  links, plus the file name) once that is known. That comes from a cache, or from a look at the folder
  on a pool thread (one look per folder, the stores made meanwhile share its answer), never on the
  window's thread and never under the gate's lock. Until then neither it nor a newer store of the same
  file name runs. Only a folder that was there is cached; one keyed while away is looked at again at the
  store's open, and until then (or its end) a newer store of its name waits: part files are named by
  their download. What is verified is always held: a check whose bytes were
  dropped meanwhile verifies nothing, and a download is finished only when its part file holds every byte.
  The **close result** (`PartStore::Closed`) says what the record may claim. `Pending::Write` (a
  removal that keeps the data) writes what is queued and syncs. The result is then the bytes the writes
  put in the file, or only the earlier synced ones if that sync failed (`failed`, logged as well).
  The kept record claims what was synced at the click, then what the result says. A kept download
  taken up again before the result holds the old store's written bytes at once (`restoreWritten`). It
  claims them after its own sync, which runs after the old store's last task; if the old closing sync
  failed it drops them (`dropWritten`) and fetches them again.
  **At quit**, the "saving downloads" stage first waits for the stores still closing, within the
  quit's time cap: `PartStore::waitClosing` drains their queues, then delivers their results and the
  gate's waiters, before each download's own `syncNow`.

**Range scheduling**: missing ranges are split into chunks of `source->preferredRequestSize()`
and handed to RangeSources in state Ready; rarest-first across known `available()` maps, never
the same chunk to two sources unless endgame (< 2 % left). Slow sources (< 2 kB/s for 30 s while
others are fast) lose their chunk. Data arrives via `RangeSource::data()`.

**Source discovery**: on start (and every few minutes while incomplete) the engine calls
`findSources()` on every plugin with `CanFindSources` whose hash kind is known, and
`lookupHashLinks()` on plugins with `CanHashLinks` to learn more hash kinds, which unlocks more
networks. Candidate (size+name) links are tried too: the first verified unit confirms the link
(then it is published with `publishHashLinks`); a mismatch discards it, costing one unit.

**Copies matched only by name and size** [merge-1]: one identity is the *judge*, the one that
verifies the smallest units and is known completely: BitTorrent piece hashes once the torrent's
metadata is there, else eD2k part hashes (AICH is not used for verification, only to keep the right blocks of a failed part), else the TTH tree, else
the whole-file hash of the identity the download started with. Blocks from a candidate source are
accepted only where the judge can verify their unit (never mixed in unverified); the first verified
unit confirms that network for this download (the source row says `(confirmed)`, its hash becomes part
of the identity, except for a folder's inner file); a failed unit bans that source, and after
`Tuning::candidateNetFailures` (3) different sources of that network failed, or when every candidate of
it failed, the network is dropped from the download (`The eD2k copy is a different file: dropped`; eD2k
and Kad count as one copy). Waste cap: an unconfirmed network has at most
`Tuning::candidateUnitsInFlight` (2) units of the judge in flight or unverified at once (two pieces of a
torrent, two 9.28 MB eD2k parts), so a wrong match costs those units. With only a whole-file judge (no
part hashes, no torrent) candidates are used only provisionally ([engine-4]) and the whole file is the
unit. At completion every known hash kind is compared: a kind only a confirmed candidate brought that
disagrees is reported in the status (`Complete, but the eD2k copy was not the same file ...`), dropped
from the identity and never published; a disagreement of the judge's own kinds fails the file as before.
Started from the plain-file side with a candidate torrent: the part file runs with eD2k / TTH / whole-file
judging while the torrent's metadata is fetched (wanted files none); once a piece the part file holds
matches the torrent's piece hash the download is promoted into the torrent and the judge becomes the
piece hashes (a mismatch rejects that torrent, the next candidate torrent is tried, then BitTorrent is
dropped). Started from the torrent side: candidates wait for the metadata (no unit to judge before).
A torrent an index called a folder whose metadata shows one file becomes a plain-file download (that
file's name and size). The background *Search by name and size* runs for the file, or for each large
file of a folder (up to 4, the largest first), on every connected searchable network (eD2k / Kad only
without a trusted ed2k hash, Rats only without a torrent), accepts `sameFile()` hits (plain files,
single-file torrents, inner files of folder torrents, whose file lists it asks for), and repeats with
back-off (2, 5, 10, 20, 30, 60 min) while the download has fewer than 20 sources or more than 15 min to go.

**Completion**: files are moved to the incoming dir, all hashes are computed (the Library hasher
does btih-independent ones: ed2k + part hashes, AICH, SHA-1, TTH, SHA-256), stored in the DB,
published as hash links, and the file is shared like any library file (if `transfers/shareCompleted`).

Limits: `transfers/maxDownloads` active at once (others are `Queued` = "Locally Queued");
pause/resume/cancel/priority per download; everything is restored after restart.

**A start without its folder** [btaway-618]. A download with data on record whose folder is not there at a start (a drive
not mounted, a share that does not answer) is not started again from nothing: nothing is made at that place, its record
and its claims stay, its row says "Waiting for its folder" (no place in the queue, so its other networks stop too) and it
goes on by itself when the folder is back (looked at every 10 s off the main thread: the BitTorrent worker's
`lookHeldFolders()`, the engine's `PartStore::open()` on the store's thread). The same when the folder is there but on
another drive than the one its data was written on and holds none of its files: the drive is noted as the delete rules note
it (`mx::storageRootOf`: root and volume identity) in the torrent's record (`dataDrive`, for its save path) and in the
download's engine state (`partDrive`, for its part file's folder) when its data is written there, or at the first start that
finds its files there (records of 6.17); `mx::notedDriveGone()` says the noted drive is not the one there now (the same root
with another identity: another stick at the same letter; or a root above the noted one: the mount point of a drive not
mounted, a folder made again on the disk below). Round 8: a torrent is released by the noted drive itself only (the same
root and `mx::compareIdentities` Same). Every other answer (Different: another drive, or the same stick that Windows named
anew on another computer or after a reinstall; CannotTell: an identity of another kind, as Linux reads "uuid:" or "fsid:"
by what it sees at that moment, or none read; a drive mounted over the noted place) holds it; with files at its names the
pieces its resume data said it had are read on a thread of their own, one torrent at a time (`Worker::proveHeld`): every
one hashes right, and there is one at least, and they are its data: the drive is noted as read now and it is added;
otherwise it stays held, nothing written, renamed or made, and is not read again in that session unless the drive read at
its folder changes. A record without a noted drive, or one noted without an identity, is told by its place, as before.
Windows notes "guid:" as 6.17 did. A record with the mark of a take of a development build (`takePending`) goes back to
its folder of before the take (`dataDriveOf`); without it, it waits for good. Without a noted drive, a folder that is there without its files is as before (deleted files are
downloaded again). The same for a part file there on another drive than the noted one: its claims stay, its marks
"verified" go (`PartStore::recheckAllUnits`), so each unit is hashed again before it counts and one that differs is fetched
again. Every release of a held torrent goes through that look (also the I2P start timer): one look per folder, each on a
detached thread of its own, never a second one for a folder while one is out, at most four out at a time (a hard-mounted
NFS share that hangs holds only its own downloads and one place). Pause and Resume while it waits are kept for when it is added, and so is Select Files: the add
wants what was chosen (`Worker::sessionAdd`), and a file ticked meanwhile meets the free-name rule below as an unwanted one
would. Verify File while it waits changes nothing ("Cannot verify ...: the file cannot be read (...). Nothing was
changed."), and a unit that cannot be read because the part file is not there (a drive pulled during a check, the file,
its folder or its drive gone) is never counted as damaged: `PartStore::queueVerify` keeps its claim and stops the store as
for a write that fails, Verify File ends with the same answer. A unit that cannot be read while the file is there (a bad
sector) is fetched again, nobody blamed, as before. Remove with Delete Files while it waits gives the delete the noted drive (`Download::heldDrive`, the torrent's
through `TorrentSnapshot::folderDrive`, also for a row without a torrent store), never the one there now: the user is told it was not deleted ("its drive is not
connected, or another drive is in its place") and the delete waits in pending-deletes.json as one of the last session does;
a later start with the noted drive there carries it out, one with its folder gone from that drive ends it. Its place is
noted through a link that dangles while the drive is away (the link's target). A delete of the last session that is
dropped (its folder is not the one it was, older than 7 days) leaves an unfinished download's files withheld from sharing
and tells the user where they are.

A plain download is not promoted to a torrent whose file shares a piece with a file at its place that the download did
not make (`Download::tryPromote`): libtorrent would write that piece's part into it; it goes on from its other networks.

A torrent at 0 % has its drive noted once its folder is there (`Worker::noteDataDrive`), and a noted drive holds it with
nothing on record; a Change Destination that a stop cut before the move began waits, paused, when the drive it goes to is
away (`Record::movingToRoot`, `Worker::settleCutMove`).

**A finished torrent never fetches by itself** [btaway-618 round 6]. A torrent finished with its files (`Record::complete`,
set in `checkFinished`; a row, not a library seed or a rowless one) is added at a start in libtorrent's upload mode, not
auto-managed (libtorrent would end the upload mode of an auto-managed torrent after a while): it asks no peer for a block
before its check has ended (`Worker::holdInParams`, the marked block in `restoreRecord`). A file of it that changed while
OctoMX did not run (its `origins` or `leftOwn` identity differs) or is longer is judged first (`judgeChangedAtStart`, the
positive proof of `leftoverIsOwn`): the torrent's is checked in full, somebody else's keeps its name and the torrent's
takes a free name; a shorter file makes it checked in full. When the check ends (`uploadHoldChecked`) a whole torrent
leaves the upload mode; one that is not stays in it: it seeds what it has (never paused for this: the data guard pauses
no row's torrent), the snapshot says `filesMissing`, the row says "Complete, seeding what it has: ..." or "Complete, not
seeding: ..." with "its files are not all in its folder (Resume downloads what is missing)", and only the user's Resume
(`setSeedingPaused(false)`) or a file ticked fetches. A check the user (Verify File) or the engine asks for is not held:
what it finds missing is fetched, as before (the crash rule: a row that became complete in a session that was not closed
properly is checked at the next start and fetches its damaged pieces). `Torrent::uploadHold` is the one answer to "may it
fetch now", and `Worker::letFetch` the one way out of it (the user's Resume, the engine's `resumeTorrent`, a check asked
for); a torrent restored with a new record because its own did not read is held the same way (`holdUntilRow`: the engine's
resume by its row lifts it too). Unfinished downloads are as before.

**A file the torrent did not make at the name of an unwanted file** [btaway-618]. libtorrent writes the pieces an
unwanted file shares with a wanted one into a file it finds at its name when the torrent is added. At every add
(`Worker::sessionAdd`: a start, an add again, a drop's add, a fetch's) such a file that the record does not prove the
torrent's (`Record::origins`: noted when libtorrent made it, unchanged since) makes the torrent's file take a free name
beside it ("b (2).bin"); the other file is never touched, and the torrent's file is downloaded under that name if it is
ticked later. Without that note (a record before 6.11, a file system without birth times, a file libtorrent made and
never wrote: 6.11's "file too short") the content decides (`leftoverIsOwn`): no longer than the torrent's file, and
each piece's share in it hashes right with the other files of that piece as they are on the disk, or is zeros in a piece
the torrent does not have (a piece it has must hash right: libtorrent reads an unwanted file that is on the disk, not
its part file). Such a file is the torrent's and keeps the name; the answer is kept for that file
(`Record::leftOwn`). Anything else (bytes the torrent cannot account for, longer, a link, more than 1 GiB to read) is
somebody else's. A file of zeros where the torrent has nothing is the torrent's: nothing in it can be lost, as for the
delete rules (`provenOwn`).

**Networks without hashes** [slsk-1] (Soulseek). In the search list Soulseek files have rows of their own, and
the rows of other networks with the same name and size get the same users as candidates, checked unit by unit
as above. A copy with a hash never takes a Soulseek row over: nothing can check that hash against files without
one, and a single fake would make every real source fail. A file no network knows
a hash of comes from **one user only**, because nothing can prove two copies equal (`Download::oneCopy()`):
up to four users are asked, the first one that sends is the copy, the others leave their queues. When the source of the
held part (a user, or the web links) stays away longer than `Tuning::copyPatienceMs` plus the time fetching the held part
again would take, another copy is taken from the start, of a user or of a web link; the two are never joined. Which copy the held bytes are from (user and remote
path) is stored in the same blob as the held ranges, and one function, where bytes enter the part file, refuses any other
source (`Download::copyAccepts()`). The name of a part file belongs to one copy: without a hash the first byte always goes
into a file whose name never held a byte (`Download::needsNewPart()`), so no older record (a power cut, Restart Download, a
kept part taken up again) can continue a file with the bytes of another copy, and nothing is finished before the part file
was compared with what its record claims. A magnet that never gave its file list cannot check anything either: after
`transfers/metadataTimeoutSec` its part file is such a file, and the torrent checks it piece by piece when the list comes. Such a source sends from one offset to the end
(`RangeSource::forwardOnly()`): the scheduler gives it one long run of missing bytes (the second half when
others work too), skips at most 8 MB others have filled meanwhile, and lets it end when nothing is left ahead of it. [slsk-1] The
other sources take the run ahead of it last, and from its end, so the two meet instead of sending the same bytes (bytes a
player waits for, and the sequential or first-and-last order, are taken first wherever they lie); in
the endgame a source asks again only for bytes still missing, never for what another request merely covers.

[ghost-618] (issue 73) **No file data without a row in Transfers.** File data is received for a download only
while a row for it is in the list (the engine's list, which Transfers shows whole; a stream's download is in it
from Play until its stream ends, never stored, so none after a restart). The doors: BitTorrent's worker (an add
that no rows tell names is upload only until one does, `TorrentBackend::expectRows`, `torrentsWithRows` from the
engine's start, at once when a row's torrent becomes known, and within a second of every change; a torrent a tell
does not name is held upload only, paused when not complete, not auto-managed, and a later tell that names it gives
back exactly what it was; before any tell has come nothing is paused or judged, it only stays upload only; a session
made during a run, the one for torrents only over I2P, starts with the last tell; a watch on libtorrent's payload
counter holds what nobody knows), and the engine's sources
(`Download::issue` asks nothing, `Download::onSourceData` writes nothing, for a download the list does not hold).
What is blocked is a WARNING line of `mx.guard`, `blocked: data for something that is not in Transfers: ...`
(one an item, then at most one every 10 minutes with a count; past 20 items in a run one line a minute for the
rest; ids cut to 8 characters, kinds of folders, no names), and the problem report's section `Data without a
transfer` (the first 30 lines and the totals). Only data that tried to arrive, or a torrent that would have fetched
for something no row names and no known state explains, is "blocked": a stream's torrent of an earlier run held at
nothing, a torrent leaving, a kept seed and a library seed are counted by the start's audit line only. A download
of the engine that its list does not hold goes quiet: its source connections are closed, nothing is asked or
opened, nothing is scheduled again. The counter file is written by the disk writer, at most every 10 s and at a
clean close, never on the thread that saw the block. Nothing is deleted by the guard. Outside the
rule (not file data into the user's folders): the update package, Web index answers, server and node lists, the
DHT, torrent metadata (ut_metadata, magnet probes), trackers, hash and AICH recovery data.

## Uploads / sharing (Library)

`Library` scans the shared folders, hashes files in a background thread pool (results cached in
the DB by path+size+mtime), and pushes the list to every plugin (`setSharedFiles`). Plugins with
`CanServe` serve data through `LibraryAccess::read()`. Uploads are reported with
`uploadChanged` and shown in the lower Transfers pane. BitTorrent: completed torrents keep
seeding; library files can additionally be seeded as single-file torrents (`seedLocalFile`,
setting `bt/seedLibrary`). [iss-9] After a restart those library seeds are in `torrents()` at once
(from their records), but libtorrent gets them after the plugin's `init()`, 64 at a time, so the
start and the listening socket do not wait for thousands of them.
[pub-618] The background reading of the shares (the library's hashing, library seeds, ed3k trees; never a finished
download's hashes or Verify File) holds back while programs wait for memory (Linux `/proc/pressure/memory`,
`mx::PressureHold` in `mx/hash_gate.h`); inside a container that file reports the host's pressure, which is left so.
Making a library seed reads the whole file once (on one background thread, behind the library's
own hashing); its record, `.torrent` and resume data are written when it is added and reused at
every start. [iss-47] B6 / [seedkeep-617] A library seed whose file is offline (its shared folder
is not there) or away (missing below a shared folder that is there, `LibraryAccess::awayFiles()`,
told as offline: `mx/offline_files.h`) is paused and keeps its record; back with the same size
and time it seeds again without a reading. It goes, record included, when the file is back with
another size or time (made again once), when the library forgets the row (90 days, the shared
folder removed, Don't Share), or when BitTorrent is switched off for its folder. A file not there
at a start is held until it is listed and there; one listed at another place with the same torrent
(moved within the shares, a copy) is seeded there. A torrent without its row waits only for a file
whose folder is offline (`OfflineFilesSink::setAwayFiles()` tells the away ones apart).
[seedcopy-618] The same file shared at two places (same name and bytes: one torrent): a place that
leaves the list while the other is listed takes only itself out, the torrent stays. When the torrent
was made at the place that left, it goes on from the copy without a reading (removed and added again
there, `BtPlugin::seedFromCopy`) if the copy was read in this session and is listed with the size and
time of that reading; else the copy is read again once, as before. A copy that is away or offline
stays known: back as it was, nothing is read.

**Uploads that take nothing or very little** [ed2kslots-617, stall-618] (`mx/upload_stall.h`; eD2k,
Gnutella, Soulseek, the OctoMX network). The stall rule: a downloader that took under 60 KiB in a
window of 60 s (`kStallWindowMs`, `kStallBytes`) while data waited for it, most of that time for the
link and not for the limit, goes back to the queue when someone could have its slot (hold 90 s,
doubled per further one within an hour, at most 16 min). The slow rule: under a tenth of its even
part of the upload limit over a sliding window of 5 min, a slot a minute per network, no strike.
Both read what the downloader took, per connection: all written to the connection (every file of a
kept-alive Gnutella connection, its response headers too) less what still waits, as the system tells
it (`mx::systemUnsent`), never less than before (`mx::TakenMeter`). Linux (SIOCOUTQ) and macOS
(SO_NWRITE) tell what they hold unsent and unacknowledged: the figure is what the downloader
acknowledged, exactly. Windows 10 1703+ tells only the part in flight (SIO_TCP_INFO's
BytesInFlight). There, written less that is what was acknowledged plus what the system holds unsent.
It falls each time the downloader's window opens, so the meter keeps the highest figure. That
figure is never below what was acknowledged, and never above it by more than what the system holds
for the connection now (unsent and in flight), so by at most Qmax, the most it holds (its send
buffer: the ideal send backlog, as the program does not size it). So a window's rise is what was
taken, give or take Qmax, and the lead is had once per connection, not once a window. A downloader
that takes nothing is seen at most Qmax / 60 KiB stall windows late, the slow rule at most Qmax /
(what it falls short by in 5 min) windows late. What an honest downloader took is not seen where it
was counted when it was written, before it was taken: if Windows makes that buffer smaller, up to
the difference, once. Where the system tells nothing (Windows before 1703, Wine), written less Qt's
buffer is the figure: what went to the system counts as taken. eD2k counts the downloader's requests
there (`Ed2kConnection::systemUnsent`). The OctoMX network reads librats' own figures (acknowledged
bytes on UDP and on Linux TCP, else what went to the system). [stall-618] Since the figure never
goes back, the few hundred bytes of a Gnutella response's headers no longer start the windows
again, nor does a new file asked on the same connection (6.17 started both windows there: a
downloader that asked a small new file before each window ended kept its slot while what it did not
read fitted in the buffers). Known limit: an eD2k upload that moves to the client's new connection
(the old one closed, its end not handled yet) starts both windows again from the new connection's
figures, so a client that takes nothing and makes its upload move before each window ends keeps
its slot until the session's hour (`kSessionMaxMs`); 6.17 kept the old connection's figures there
and found nothing at all while data waited.

**The Speed column of an upload** [upspeed-618] (`mx/shown_rate.h`, issue 69; eD2k, Gnutella, Soulseek,
the OctoMX network): `TransferInfo::shownUpBps`, what the downloader took (all written to its connection
less what still waits there: the socket's buffer and `mx::systemUnsent`; eD2k: its file data only, the
connection's other packets, such as our requests of a download from the same client, left out of both
(`Ed2kConnection::dataOut`, `dataUnsentKnown`); the OctoMX network: its frames
handed to the link less those the link still holds, `HandedOrder`: the frames of every upload of one node
and its other traffic in the order they were handed, taken off by what the link acknowledged since the
last sample or, where librats has no such count, by how far all handed less its backlog went; a count that
went back is a path that started again, what waited on it is lost; that count is of librats' wire, with
its framing, tags and pings, and is turned into bytes handed by how the two went together so far, and the
order never holds more than the backlog and 64 KiB beyond what was handed in the last two samples, so a
link that is never idle does not drift), never less than before (a `TakenMeter`
of its own: the rules' meters are not read or moved), sampled once a second. The mean runs from one
sample with bytes taken (a rise) to the newest rise over the rises of the last 5 s, or of twice the
longest of the last three gaps between rises when that is longer (at most 30 s), at least two gaps back
and over an even number of gaps where that is not over a pause (steps that alternate big and small). A
rise counts for the timing only when its bytes since the rise before reach 1460 and an eighth of the
largest rise of the 30 s up to it; smaller ones add their bytes to the next (60 B of requests a second
beside steps of 180 KiB every 11 s made the gap 1 s and the figure swing); after 30 s without one the
rises start again. A reader behind the system's own receive buffer takes in steps (16 KiB/s on a line of
MTU 1500: about 130 KiB every 8 s) that a fixed 5 s window showed as 0 and 1.7 times the rate. A step late by half
its gap holds the figure, later it falls; no rise for 5 s (or twice that gap) shows 0. A new upload does
not show its first interval when it takes bytes (the receive buffer filling); the next rise shows the rate.
A gap of the clock starts again. Where the system tells nothing what went to the system counts as taken.
eD2k counts the wire bytes of its data packets (as the limit and the log's "took" do): for a file that zlib
compresses its progress runs ahead of its Speed. Shown by the Speed column, Up Speed of an upload row,
their sorting and a file's Up Speed (`fileTraffic`). `rateUpBps` keeps its meaning (handed in the last
second) and is what the totals add up: the line under the uploads, the title, the Bandwidth page; the
status bar and the limiter read the networks' own counts. BitTorrent and ed3k give no `shownUpBps` (-1):
`rateUpBps` is shown (`mx::shownUpRate`).

## Bandwidth

`RateLimiter` (core) holds the global up/down limits. Non-libtorrent plugins call
`acquire()`/`account()`. Once per second the core gives libtorrent what is left of the global
limit (never less than 25 %). `BandwidthService` samples the totals once per second.
[bw-1] One shared budget: wire bytes of transfers that did not pass `acquire()` (libtorrent within
its budget, protocol messages of transfer connections) are charged to the same buckets ([bw-2]:
search and discovery traffic is not, see below); libtorrent's budget yields a
fifth of the limit per second while the others are refused tokens, never below half of it (the 25 %
above is now 50 %; [bw-2] replaced by the fair shares below). LAN peers are exempt unless `bandwidth/limitLan` (`exempt()` / `accountExempt()`).
The limits in force (schedule, "your limits win until the window ends", upload minimum 10 KB/s) come
from `mx/bandwidth_limits.h`, the same code the UI uses.
[bw-2] Second by second: the shared bucket holds 100 ms of the limit and refills smoothly; every
100 ms each network's rate is measured and the limit is shared max-min fairly between the networks
that want more (`acquireFor(dir, net, bytes)` refused them, or libtorrent reports bytes waiting for
its limit with `reportWaiting()`); while another network wants more, a network gets no more than its
share, otherwise all that is left. [i69b-618] Tokens that nobody takes would overflow, so whoever
asks may take them, beyond its part, without their being charged to its part or to its network's
part (but not what the uploads refused at their last ask own meanwhile, below). An upload whose client reads slowly asks for a whole batch at a time and is refused, so it
counts as wanting more and keeps an equal part. Without this rule, an upload that could take more
was held to its own part and the rest of the limit went unused. Among the uploads that use their
whole part, the one that has had the fewest spare tokens lately gets them first, so the first to ask
does not take them all. While BitTorrent wants more, and for a second after its reports came late or
after it sent less or stopped, nobody gets these spare tokens: its bytes are charged after they moved,
so the bucket's tokens may be ones it is about to report, or a reservation it did not use for time
already gone; when that hold ends after a second that went out at the limit, what nobody took
meanwhile is dropped as time gone (r3), so it does not go out at once. [i69b-618] r2 The uploads ask in turns of the window's thread (eD2k's
pacer every 40 ms, the others' timers every 25 ms), and on a busy computer those turns come late.
While an upload was refused at its last ask, its part and the bucket hold the whole time since then,
up to 300 ms, and nobody else takes those tokens as spare in the meantime. So turns that come every
140 or 250 ms still use the limit (before, 0.77 and 0.44 of it), and an upload with late turns
beside others that are on time still gets its part. A pause longer than that is made up for up to
300 ms only, and one longer than 0.6 s not at all: at most 0.3 s of the limit goes out at once (and the
bucket, and r3/r4 the store below).
[i69b-618] r3 An upload whose turns come 300 to 600 ms apart beside others on time: the bucket also
holds what it owns beyond 100 ms of its part, so that part is not lost (before, 0.89 of the limit was
used). One that stays away for 0.6 s loses what was kept for it: that is time gone, and it does not go
out to the others at once. Over all of this there is a hard cap: what went out in the last second
(the grants, and every byte charged: the networks' protocol bytes, BitTorrent's reports) stays under
1.15 times the limit (r4: each part counted with its time, not in bins of 50 ms, so this holds for
every exact second; BitTorrent's report is spread over the time it covers in parts of 50 ms). While the
cap holds, what accrues is kept (r4: up to 0.15 s of the limit beyond the room, what the cap lets out
beyond the limit in a second; r3 kept up to a second, and after a stop it went out at once) and goes
out when the last second allows, so a thread that is late all the
time still uses the limit (turns 100 to 250 ms apart with stalls of up to 3 s: 0.998 of it, worst second
1.15, worst 2 s 1.10; the real busy loop of 50 to 250 ms: 0.986). BitTorrent's bytes cannot be refused
(they are charged after they moved), but they count, so the others wait while it is over; not what it
moved beyond its reservation (its debt, r4): that it pays back itself, handed less, and the others do
not wait for its lumps. What libtorrent itself sends beyond what it was handed (more than 2 s of it in
one report: an unchoke burst, a worker that hung) and beyond the budgets it was told in the last second
(after a cut it still moves at the budget of before for a while) is its debt too while LAN peers are limited,
except in a report that comes more than a second after the one before (seconds of honest bytes then) (r5, r6;
before, it was dropped and never paid back: 4 times its budget for 1 s, 10 s on the wire at 1.151 times
the limit). With LAN peers not limited (the default) it is not, as its report then holds its LAN
class as well. The debt is capped at 4 s of the limit and BitTorrent is handed at least half of its
share while it pays: a full debt at a twentieth of the limit takes about 160 s. A change of the
limit (lowered, raised, off and on) empties the last second: bytes of the old limit do not hold the
uploads under the new one. So the promise is: in any second at most 1.15 times the limit; over a longer
window T at most the limit times T plus the bucket's depth (100 ms of the limit; where uploads ask late
the catch-up's 300 ms and the store's 150 ms more), which the bucket held when the window began (over
10 s: up to 1.01 or 1.055 times the limit; measured at most 1.002), plus what BitTorrent added to its
debt in that window and did not yet pay back. The 10 s limit line reports, per network, how
long its uploads took to ask again after a refusal, and BitTorrent's reservation and debt.
libtorrent's budget moves halfway to its share every 100 ms (the
plugin polls it every 200 ms, accounts its bytes every 100 ms, which the bucket reserves ahead of the
report). Under a limit libtorrent hands out quota every 100 ms and keeps in flight, over all peers it
downloads from, an in-flight time of its budget (0.1 to 0.5 s, starting at 0.12 s, adapted once a
second to the peers' round trip: longer while it stays under its budget with nothing waiting for
quota, shorter while much waits), split among the peers, at least 2 blocks each; a libtorrent peer
plugin (`src/net/bt/bt_pacing.*`) sets it on every connection, as the setting itself is replaced by
each peer's "reqq". Without a limit libtorrent's defaults. Measured with `tests/engine/bw_slice_probe`
(see `docs/status/bw-2.md`).

**What the limits cover** [bw-2, owner's rule]: the download and upload limits are for file
transfers only. Search and discovery traffic is never slowed down and never charged to the budget
(so a search never takes allowance away from a transfer and a limit never makes a search slow); it is
still counted, so the Bandwidth graph shows it.
- Counted against the limits: BitTorrent peer connections (payload and peer protocol), HTTP / HTTPS
  sources, eD2k peer connections (file data, hello, hash sets, source exchange, queue), Gnutella
  HTTP downloads and uploads (with their request headers), Soulseek file connections, overlay file data (the data channel).
- Exempt (counted for the graph only): BitTorrent DHT and trackers; eD2k server connection (login,
  searches, source lists) and all eD2k / Kad UDP; Kad; Gnutella ultrapeer connections (queries, hits,
  pings), the Soulseek server and the messages between its users, Gnutella UDP and the first bytes of an incoming connection; web index queries; Rats
  searches and file lists; overlay control channel, pub-sub, presence, chat and search; LAN peers
  unless `bandwidth/limitLan`. Plugins report exempt bytes with `accountExempt()`; the core treats
  Kad, Web and Rats as exempt whatever a plugin calls.

## Overlay (the OctoMX network)

Our own peer network gives the classic WinMX social features: chat rooms, private messages, browse a
user's files, whois, hotlist presence, the hash-link registry and direct file transfer between
OctoMX clients (as a RangeSource). Design to be finalised from `docs/research-librats.md`.

## Conventions

* Namespace `mx`. Classes `CamelCase`, files `snake_case.{h,cpp}`. No exceptions across module
  boundaries. No `using namespace` in headers. `QStringLiteral`/`tr()` for UI strings.
* Logging: `qCDebug`/`qCInfo` with a category per module (`mx.core`, `mx.bt`, `mx.ed2k`, ...);
  the app installs a handler writing `<profile>/logs/octomx.log`.
* Long operations are asynchronous; services batch UI updates (≤ ~2 Hz per row).
* Shutdown must finish within 5 s and never lose state.
