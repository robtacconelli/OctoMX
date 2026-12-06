# ed3k in OctoMX: answers to the review of the ed3k authors

This branch answers the review in ed3k-protocol/ed3k-spec issue 3. Every item has a test that failed with the fix
taken out again (the line it failed at is in brackets). After the fixes for your review, four more rounds of our own
review went over the queue, slot and router code; their fixes are in the same commits (see the commit messages).
Router mode is on by default and takes effect only while the node is reachable from outside.

ed3k is still experimental in OctoMX: it is not in OctoMX's main branch and not in any release.

## Questions for the authors (spec at dc2e1fe)
1. Declined kinds. 10.3 says every ROUTER stores every kind of version 1, and also lets a router decline a whole
   kind with DECLINED. A desktop router of OctoMX keeps SOURCE and KEYWORD and answers DECLINED for each record of
   NOTE and of the extension kinds (a store with no records is MALFORMED); an index node that is no router answers
   them as not responsible. Is that the intended reading, or should a router that declines kinds not set ROUTER?
2. Magnet links. Protocol.md 13.2 defines `ed3k:file?b3=...&sz=...` and extensions/torrent.md 7 puts that link
   into a magnet as `xs=<url-encoded ed3k:file link>`. OctoMX writes the `ed3k:file` link and the `xs` form (with
   `xt=urn:blake3:` and `xl` beside it when the size is known) and also reads `b3=`/`sz=` in a magnet. Which form
   do other clients write?
3. BUSY and DECLINED for sources. 10.4 "Deadline" counts a source store as done on "a responsible answer other
   than BUSY"; 10.3 "Publisher" judges a store ignoring BUSY and DECLINED. OctoMX ignores DECLINED for sources too
   (a source declined everywhere is offered again in 10 min). Which is meant?
4. Unanswered SlotOffer. 12.5 treats an offer that is not answered as failed, so the uploader keeps the place.
   OctoMX leaves an offer open up to 20 s while its download engine opens the source (a source in backoff takes
   some seconds), then lets it end unanswered; NOT_FOUND only when the download will not open that source. Is a
   wait of that length acceptable to uploaders?
5. A link with a BLAKE3 root and no size cannot start a download: the size a source tells is only its claim (7.1).
   Should a link always carry `sz`?

## Not done
- IPv6 (the socket is IPv4 only); serving partly downloaded files; source exchange between peers; ALIAS records
  (eD2k hash to root); the derived eD2k user hash (eD2k works exactly as before); notes; the optional extensions;
  credits, market and the hoster proxy of the draft.
- Records are not kept over a restart; the level of a file at an index node starts at 0 again after one.
- The operating system is not told that OctoMX opens `ed3k:` links (opened from the command line, pasted or typed
  they work).
- Not seen live: an upload to another client, a punch through a real router, publishing.

## Your review, item by item
Spec read for every item: Protocol.md at dc2e1fe (the commit the branch was written from), extensions/ip-diversity.md,
extensions/bootstrap.md, extensions/torrent.md (section 7, links), proto/ed3k.proto. Every fix has a test that failed
with the fix taken out again (the file edited back, built, the one test run); the line it failed at in that run is in brackets.

| review item | done | test (failing line without the fix) |
|---|---|---|
| bug 1: recheck, BUSY retry_after, SlotOffer | recheck 0 stays, 1800 to 14400 comes back then (1..1799 read as 1800), BUSY waits retry_after (0 = 60 s, above 24 h = 24 h); a SlotOffer is answered with a FileRequest on its exchange, NOT_FOUND when nothing more is wanted, DENIED when not queued, unanswered while an own stream is open | tst_ed3k_queue comesBackAtRecheck (222), busyRetryAfter (251), slotOffer (277) |
| bug 2: 4 h rule lost | the avoid list lives in the plugin (SourceHub), not in the file's values, and is kept in `ed3k/avoid.txt` (wall clock) | avoidedSourceIsRemembered (364, after a restart; that the engine deleting the source no longer matters follows from where the list lives) |
| bug 3: a bad first block | before a block passed: size and values dropped, nothing counted, the sender and every source of the values avoided 4 h; blocks that arrived meanwhile wait for values, not judged against none | badFirstBlockSparesHonestSources (409 honest source blamed, 404 value source not avoided) |
| bug 6: one stream per download | one file stream per uploader: the downloads at one uploader take turns; a stream with nothing asked for 5 s gives the uploader to a download waiting for it | oneStreamPerUploader (317), tst_ed3k_network publishSearchDownload (83) |
| bug 7: uploader loses places | a lost connection, ping timeout or refusal keeps the place 30 min after the loss; a slot holder whose stream closes keeps the slot 30 s | uploaderKeepsPlaces (447 place, 452 slot) |
| bug 8: post-quantum group | X25519 only (`SSL_CTX_set1_groups_list`) | tst_ed3k_transport connectAndTransfer (90, the group was X25519MLKEM768) |
| 12.3 compressed blocks, raw=true | BlockRequest.raw no longer set; a Block with `plain` is decoded (zstd profile of 5.3), a wrong length or dictionary is a protocol fault | compressedBlocks (463) |
| 12 ratio rule | below 20 KiB/s upload limit, file bytes in at most 3, 4 or 5 times the limit | ratioRule (518) |
| 10.2 offline, sleep, refresh, bare connect | offline after 2 min without a connection or datagram while attempts at 4 sites failed (nothing counts then, the failures since the last sign are void); a resume from sleep (timer more than 2 min late) voids earlier failures; a second failure with no sign of the network since the first is held; afterwards every bucket and contact is looked at within 5 min; refresh sends a KadRequest; only a KadAnswer resets the count, an Error neither counts nor resets | tst_ed3k_network offlineAndSleep (297, 304, 313), maintenanceAsks (358) |
| 9.2 address moved | within 10 min after a local signal (end of offline, resume from sleep), the 3 newest reports from 3 sites naming one new endpoint move the adopted one | addressMoved (377) |
| 4.6 256 open per site | 64 per host and 256 per site, closed BUSY | openConnectionsPerSite (388) |
| 11 per-site bound over all targets (bug 4, index side) | records counted per publisher host and site over all targets and kinds (beyond: REJECTED), all records together (beyond: BUSY); bounds are local policy: 20,000 per host, 50,000 per site, 1,000,000 in all. Done here since it was a MUST in Step 1's list; the other index items (bugs 5, 10, 11's index items, 10.8) wait for Step 2 | indexBoundOverAllTargets (411, 414) |
| links | `ed3k:file` read strictly (13.2: scheme in any case, kind and names case-sensitive, b3 base32 with the padding and spare-bit rules, sz decimal without sign or leading zero, repeated b3/sz/dn/ed2k invalid) and written as the template; magnets carry it in `xs` (extensions/torrent.md 7) when the size is known, else `xt=urn:blake3:` as before; `xt=urn:blake3:`, `b3=` and `sz=` in magnets are read; a search hit's link is the `ed3k:file` link; the link is taken wherever magnet and ed2k links are (download request, search box, paste, open with, macOS URL event) | fileLinks (447 without the dispatch, 469 without the spare-bit check) |
| bug 9 IPv6 | the socket is IPv4 only: the plugin refuses a socket of another family, datagrams from IPv6 addresses are not read, so the IPv6 paths of Punch and of the reach classes cannot run | ipv4Only (568) |
| bug 11, client items | store verdicts: a store is judged over answers other than BUSY and DECLINED, REJECTED and OLDER count (source: stored, keyword: 20 h), BUSY alone again in 10 min, a batch target answered REJECTED or OLDER needs no lookup of its own; one index node asked beside the walk, its contacts filtered as any answer; a keyword with more than 256 files goes in several Stores; a Peer with an endpoint or relay that is not acceptable is dropped whole (10.3, the checks of `sources` in a KadAnswer); a node link with two `ep` of one family is invalid; a node list with `nodes6` not n x 34 B or a signature of algorithm 0 is refused; a contact removed for a Hello without ROUTER keeps other node IDs of its host out 1 h; before an endpoint is adopted the routing ID is that of the endpoint the first router dialled saw | storeVerdicts (411, 406), peersTableAndParts (426, 465, 472), nodeList (268, 269), links (429); the routing ID before adoption has no test (a loopback test node adopts its address at once) |
| bug 11, index items | done in Step 2, see below | |
| bug 11, word splitting and Qt's Unicode tables | not changed: the words match Python on Unicode 15.1 here (vectors); a Qt with older tables would differ, noted | |
| bug 12, transfer | uploader: an unreadable block, or one not read within 45 s, clears its piece from `have` (FileStatus at once), its ranges are no longer outstanding, the stream stays, read again after 10 min; the block being read counts as outstanding; more than 16 ranges DENIED, also above 64 in one request; BadBlock only for a block sent to that peer on that stream in the last 10 min, once per block and hour, 16 per peer and day, read and hashed off the main thread, never answered. Downloader: HashRequest 30 s, no further HashRequest on that stream after a timeout, NOT_FOUND or BUSY; only block bytes are progress, own throttle time not counted | uploaderReadsAndBadBlocks (594, 609, 617, 626, 635), hashesAndStall (663, 674, 689) |
| bug 13, transport | an exchange ending inside a frame header closes the connection PROTOCOL, a body longer than the bytes left after half-close is answered MALFORMED; a zstd frame naming a dictionary is UNSUPPORTED; Hello.agent cut to 64 bytes of whole characters; ReachTest: as A up to 3 routers, 3 s each; as asker the sites take turns, a test that asked no prober is retried after 30 s doubling to 60 min, a new address or local signal tests again at once | cutFrames (387), tst_ed3k_vectors frames (319, 334), reachTests (427, 429, 432, 436) |
| "Never sets ROUTER", prober B, router relay | done in Step 2, see below | |
| §10.8 load/spill, going down a level on FULL | done in Step 2, see below | |

Review points that do not match the spec at dc2e1fe were not changed as written; they are asked in "For the
authors" at the top.

## Router mode and the index node items
Every fix has a test that failed with it taken out (line of that run in brackets). Tests: tests/ed3k/tst_ed3k_router.cpp
unless named.

| item | done | test |
|---|---|---|
| 2 ROUTER | set in Hello only while the setting is on and the node is open (see below); a router keeps records for SOURCE and KEYWORD and answers lookups for the targets it is responsible for | relaySlotsAndClosedRouter (192), publishAndSearchAtARouter (223), tst_ed3k_core everySettingHasItsEffect (87) |
| 9.4 router relay | a router serves 16 leaves, one slot per leaf ID, 2 per host and 4 per site; full: BUSY (retry 60) and RELAY cleared in Hello until a slot is free; punching goes through it | routerRole (123), relaySlotsAndClosedRouter (179) |
| 9.3 prober B | a router sends one PROBE to the endpoint A names, 2 per target address a minute, 60 in all; not a router (or lost reachability): ok=false | routerRole (111, 118, 149) |
| 10.3 responsibility | fewer than K=10 table contacts closer to the target than the own routing ID; a leaf and a closed router are responsible for nothing | responsibility (207), routerRole (149) |
| bug 11 index items, 10.3 order | level above 15: a KEYWORD search is answered as not responsible, a KEYWORD store REJECTED, other kinds ignore the level; over the rate per host and kind a store gets BUSY per record and a search Error BUSY; per host 600 a minute; the counters end per key and minute, many hosts wipe nothing; `ext` empty with `exts` set never matches a name without extension | answersOfARouter (268, 322, 331), rateCounter (483), loadSpillAndBounds (459) |
| 10.3 declining | other kinds of version 1 at a router: DECLINED for each record, MALFORMED with none | answersOfARouter (310) |
| bug 5 paging | records ordered by H("ed3k v1 page", salt, root, publisher key), sources by H(.., salt, node ID), a random salt per node replaced every 24 h | pagingBySalt (366, 390) |
| bug 10 store rules (10.8) | a Store with signer never replaces another publisher of another site (REJECTED); a renewal from a new site or host counts there and is REJECTED at that limit, the held record stays | storeRules (408, 417, 425) |
| bug 4 per-site bound | done in Step 1 for the index node, now also with the router's bounds and a byte bound (BUSY) | loadSpillAndBounds (469), tst_ed3k_network indexBoundOverAllTargets |
| 10.8 load and spill | `load` = files x 100 / level size in every KEYWORD answer (also contacts only); a new file at a full level gets FULL, a held one is renewed; `spill` while a FULL was answered within the record lifetime (24 h keyword, 5 h source) | answersOfARouter (296), loadSpillAndBounds (449) |
| 11 with keyword-load.md 3, 4: levels | the publisher stores on Kad at level 0, and at the index node by a level per file and keyword: a refresh tries one level up first, STORED or OLDER place it, FULL moves it down (up to 15), BUSY, REJECTED and DECLINED leave it; a search follows `spill` from an index node to the next level | levelsAtTheIndexNode (513, 526) |
| own load | caps of records, bytes and answers a minute, listed below | answersOfARouter (331), loadSpillAndBounds (469) |

Load limits (local policy; 10.8 and 11 leave the numbers to the node):
- a router: 40,000 records, 32 MiB of records as they take the heap, 1,000 records per publisher host, 2,500 per
  site; an index node: 1,000,000, 1 GiB, 20,000 and 50,000. Per target: 8 hosts and 32 sites per file's sources,
  10,000 sources, 1000 files per key, 2000 per site, 3 records per file, level size 100,000.
- answers: 600 requests a minute per host (then Error BUSY 60), 300 a minute per host and kind and 600 records a
  minute per host (stores: BUSY per record, searches: Error BUSY), 3,000 signature checks a minute in all (index
  node 6,000 records per host, 30,000 checks), 12,000 answers a minute (index node 120,000); record answers take at
  most a fifth of the user's upload limit a minute (at least 256 KiB; no limit: 4 MiB, an index node half of the
  limit or 256 MiB), one host an eighth of that (at least 64 KiB); then Error BUSY 30. Answers with contacts only
  are never refused for it.
- relays: 16 leaves (9.4 asks at least 1, SHOULD 8), 2 per host, 4 per site; PROBEs as B: 20 reach tests a minute
  per asking host, 2 PROBEs per target address per minute, 60 a minute in all.

ROUTER: set in Hello while the setting is on and the node's NAT class is open (9.2: PROBEs from two sites or two
connections nobody asked for; in a named test network a private address counts as open). When it is lost, new
connections see no ROUTER and no RELAY, the node is responsible for nothing, refuses Relay as UNSUPPORTED and answers a
reach test as B with ok=false; held relay slots stay with their connections. The setting "Act as an ed3k router" is on
by default, on the ed3k settings page with a tool tip, in the settings registry test, and restarts the node when
changed.

Spec notes and limits of Step 2:
- other kinds of version 1 (NOTE and the kinds of the extensions) are declined by kind (10.3 allows it); an index
  node that is no router answers them as not responsible. Left as it is on purpose and asked of the authors
  ("For the authors", 1): a ROUTER that declines them stores less than the draft's "every ROUTER stores every v1 kind".
- records are not kept over a restart; an index node does not keep sources past their lifetime.
- keyword-load.md 3 at the index node only (Kad has level 0): the level per file and keyword lives while OctoMX runs;
  after a restart a file starts at level 0 again and moves down at the first FULL.
- a search follows `spill` only on an index node connection (CapIndex), one level per answer, up to 15.
- word splitting depends on Qt's Unicode tables (noted in Step 1).

