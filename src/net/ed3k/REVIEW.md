# ed3k in OctoMX: answers to the review of the ed3k authors

This branch answers the review in ed3k-protocol/ed3k-spec issue 3. Every item has a test that failed with the fix
taken out again (the line it failed at is in brackets). After the fixes for your review, four more rounds of our own
review went over the queue, slot and router code; their fixes are in the same commits (see the commit messages).
The answers to the second audit and to your answers on our questions are in the next section.
Router mode is on by default and takes effect only while the node is reachable from outside.

ed3k is still experimental in OctoMX: it is not in OctoMX's main branch and not in any release.

## Second audit (spec 523e20a)
The branch now follows Protocol.md at 523e20a (2026-12-09; `ed3k_version.h`). The vectors test reads the vectors of
that commit, the zstd section included. Every fix has a test that failed with the fix taken out again (the source
edited back, the test rebuilt, the one function run; the line of that run in brackets).

### Your answers, and what OctoMX does now
1. Declined kinds: a ROUTER stores every kind of version 1 by default, and declines a whole kind only by operator
   configuration. OctoMX now stores NOTE and all the extension kinds (3 to 18) as a ROUTER, each checked and bounded
   as its document says (`ed3k_kinds.cpp`). A whole kind is declined only through the hidden setting
   `ed3k/declineKinds` (kind numbers, empty by default); no shipped default declines anything. The parts of these
   kinds that a storing node cannot check are listed below.
2. Links: OctoMX writes only `ed3k:file?b3=&sz=` for plain files: no magnet with `xt=urn:blake3` and no `xs`. It
   still reads both old forms. A torrent's magnet is unchanged. The context menus of search, transfers and shared
   files have "Copy ed3k Link".
3. Store verdicts: a SOURCE store waits for the next refresh once a responsible node answered other than BUSY or
   DECLINED (STORED, OLDER, REJECTED), or 4 distinct nodes declined it; otherwise it is tried again in 10 min. A
   KEYWORD store counts STORED, OLDER and FULL; REJECTED (a per-address or per-publisher limit) counts with DECLINED
   toward the 4 distinct declining nodes, as keyword-load.md 3 and 10.8 say, so fewer than 4 of them mean 10 min.
4. SlotOffer: answered at once with a FileRequest on that exchange; a download that cannot take the slot yet
   parks the exchange for at most 10 s.
5. A link without `sz` is invalid (as OctoMX already read it).

### Items, fixes and tests
| item | done | test (failing line without the fix) |
|---|---|---|
| A1 every kind stored | NOTE, HEAD, MEMBER, HIDDEN, LIVE, PART, SUB, FRIEND, ANON, GATE, ALIAS, NAME, CLAIM, MAIL, PROXY, SVC at a ROUTER: grammar and sizes, the target where it can be computed, signatures last, the order of 10.7 and each document, per-target bounds (FULL with spill for the kind's lifetime), per host and site over all targets, the store's shared record and byte totals (BUSY), the paging salt; an index node without ROUTER keeps SOURCE and KEYWORD only | tst_ed3k_kinds (25 functions, each check of the list in the status file broken once and failing), declinedByConfiguration, tst_ed3k_router answersOfARouter, tst_ed3k_core everySettingHasItsEffect |
| A2 links | `ed3k:file` written, magnets of plain files without `xt=urn:blake3`/`xs`, old forms read | tst_ed3k_network fileLinks (695) |
| A3 store verdicts | SOURCE: settled by any answer but BUSY and DECLINED; KEYWORD: REJECTED counts as declining (fix round, 3); 4 distinct declining nodes: next refresh; else 10 min | tst_ed3k_router declinedStores (349) |
| A4 SlotOffer | FileRequest at once, park 10 s | tst_ed3k_queue offerAfterTheSourceWentAway (339, 345), answeredOfferWaitsTenSeconds (469) |
| bug 1 frames inside a Block | while a Block's payload is out, every other frame of that exchange waits; a stream ended mid-block writes the rest of the block first | controlFramesWaitForTheBlock, both rows (785, 799; a HashAnswer of 288 KiB on a sparse 2.4 GiB file: 827) |
| bug 2 late HashAnswer | used if it verifies, else dropped; never blamed | lateHashAnswer (1033, 1038) |
| bug 3 keyword search CPU | name words, extension and codec worked out once at store; a search compares | tst_ed3k_router searchUsesStoredWords (1108) |
| bug 4 lost reachability | the second test without PROBE drops the PROBE evidence and the unasked connections older than the first failed test | lostReachabilityDespiteOldUnasked (958) |
| bug 5 answer budget | only answers about records count; contacts only and not-responsible answers never do | answersAtTheLimits (1155) |
| bug 6 global caps | a site holding records adds one only while it holds less than 1/16 of the room left, in records and bytes (n sites fill at most n/(16+n)) | siteShare (1028, 1034) |
| bug 7 unreadable piece | every peer of that file gets FileStatus and loses its wants of the piece; told again when it is readable after 10 min; the 45 s start when the read starts, also for a held slot | unreadablePiecesToldToAll (966, 969, 973, 983) |
| bug 8 size proof forgotten | the values and size proof of the 32 files used last outlive their sources (at most 262,144 values) | tst_ed3k_network valuesOutliveSources (117, 131) |
| bug 9 prober choice | B excluded only when it is the asker or at the asker's host; a B we are connected to is fine | lostReachabilityDespiteOldUnasked (958) |
| bug 10, per-host 600 | a Store over it gets BUSY per record, compressed and counted in the answer budget (fix round, 2); others Error{BUSY} | answersAtTheLimits (1155), storeFloodSparesOthers (1283) |
| bug 10, parse before budget | records offered by all hosts bounded too: 30,000 a minute (index node 300,000), then BUSY per record; a host adds only what it was still allowed (fix round, 1) | answersAtTheLimits (1155), storeFloodSparesOthers (1268) |
| bug 10, relays4 not n x 22 | already refused: PeerRec does not parse, the request is MALFORMED (no change) | answersAtTheLimits |
| bug 10, KEYWORD results | one result per record in field order, other kinds REJECTED, 256 over all fields | answersAtTheLimits (1155) |
| bug 10, ROUTER before adoption | ROUTER only with an adopted endpoint | routingTable (1554) |
| bug 10, re-bucketing | see C2 | |
| bug 10, index node items | levels reset when another index node is used; the source batch to the one index node logged in to; a store walks no table under 10 contacts (bootstrap 4.1), it asks the index node alone | storeHoldAndOneIndexNode (1211, 1228, 1240) |
| bug 10, Punch at a closed router | UNSUPPORTED (no relay service); a held slot is still served; NOT_FOUND only from a relay | relaySlotsAndClosedRouter (222) |
| bug 10, Hello port | a ROUTER contact's endpoint: observed address, Hello's ep4 port; no ep4, no contact; one that dialled us only when that port is the observed one (fix round, 5) | routingTable (1602) |
| bug 10, test nonces | dropped at ok=false | lostReachabilityDespiteOldUnasked (958) |
| bug 10, slot hold | the hold does not count as idle | lateStreamInTheHold (1035) |
| bug 10, sentAt | kept 10 min | unreadablePiecesToldToAll (987) |
| bug 10, 24 h counts | sliding by the hour | slidingDay (1061) |
| C 7 days | KEYWORD, NOTE, MEMBER, ALIAS, CLAIM stored up to 7 days (and 1 h); the publisher signs 24 h before the switch, 7 days from 2026-12-20, and stores again 2 h before the end; spill lasts the kind's lifetime after a FULL | sevenDayRecords (262, 272, 292, 302), loadSpillAndBounds (602), tst_ed3k_kinds noteLimits (364) |
| C1 KadAnswer verifies | a Hello verifies no table contact | routingTable (1554) |
| C2 re-bucketing | on a new own routing ID every entry is placed again oldest first; misfits removed (identity churn rule), every contact looked at within 5 min; while no endpoint is adopted the table keeps the last one's order | routingTable (1554) |
| C3 coexistence with eD2K (14.2, 14.4) | not done, see below | |
| zstd checksum | the low 4 bytes of XXH64 compared, not only its length | tst_ed3k_vectors zstdVectors (277) |

### Fix round (our own reviewer, after e49788b)
| finding | done | test (failing line without the fix) |
|---|---|---|
| 1 Store of very many empty records | Spec 10.3 at 523e20a: "every record after the 256th is REJECTED, yet still counts as held ... answered per record, not Error{MALFORMED}", so such a Store is not MALFORMED here. Instead: the per-host and all-hosts record bounds count at most 256 records of a Store, and the bound over all hosts only what the host was still allowed (one host can no longer fill it for the others); every record gets its result (the ones past the items read of a field included, REJECTED; before, they read STORED); an answer about records goes compressed where that is smaller (5.3; this client now writes RLE and raw zstd blocks), so 200,000 equal results take some 30 bytes; it is counted in the answer budget by its bytes on the wire | storeFloodSparesOthers (1268 r* over all hosts; 1260 compression; 1257 KEYWORD, 1276 MEMBER results for every record), tst_ed3k_vectors zstdRunsWritten (298) |
| 2 BUSY answers of a host over 600 requests | per record, as 10.3 says, compressed and counted against the answer budget; one that does not fit what is left is Error{BUSY} | storeFloodSparesOthers (1283) |
| 3 KEYWORD and REJECTED | keyword-load.md 3: REJECTED is ignored for the outcome and counts with DECLINED toward the 4 distinct nodes; SOURCE unchanged (any node would answer REJECTED, so it settles) | declinedStores (349) |
| 4 remembered sites | the sites of each MEMBER set, ALIAS root and CLAIM zone (up to 255 a group) and the refused CLAIM zones count in the store's bytes (64 a site, 96 a group) from when they are kept until they end; a new one only within maxBytes | tst_ed3k_kinds rememberedSitesCounted (824) |
| 5 Hello port of one that dialled us | taken only when it is the observed port; else the contact waits until we have dialled it | routingTable (1602) |
| 6 two tests in a row | "the first of the two" is the earlier of the last two failed tests, so at a third failure the unasked connections before the second one count no more | lostReachabilityDespiteOldUnasked (1021) |
| 7a a store to a full CLAIM target | not cached: the weakest zone is chosen over at most 64 zones, each with up to 192 records and 255 sites, so some 30,000 comparisons, and only for a valid CLAIM store that passed the per-host, per-kind and record bounds. Site counts end with time, so a cache would have to follow every expiry; the bound is small enough without it | |
| 7b rest of a Block at the end of a stream | written at once as before, now counted: traffic, file bytes and the slot's turn | tst_ed3k_queue controlFramesWaitForTheBlock (942 file bytes, 943 traffic) |
| 7c a comment | closeDialledForTests returns how many it closed | |
| 8 section 14 | cited as 14.2 (our hash; "Costs" allow a non-derived one) and 14.4 (one peer over ed3k only, matched by its derived hash); we do not match peers, why, and what is planned: below | |
| 9 ed3k off | Load Incomplete offers the link of before ed3k (a BLAKE3 root beside other hashes changes nothing), the ed3k:file link only for a download known by its root alone, which had none; the API never returns a magnet without `xt`; "Copy ed3k Link" in the download, search and shared menus and ed3k among a new search tab's networks only while ed3k is on | tst_engine_remove keptLinksAsBefore (525), tst_api_downloads windowDownloadsAndChanges (939), tst_qa1_behaviour ed3kItemsOnlyWhileOn (303, 304, 305), tst_uib_shared unshareFileFromMenu (162) |

### Second fix round (our reviewer, after 93701ed)
| finding | done | test (failing line without the fix) |
|---|---|---|
| N1 a host past its requests filled what this node answers all hosts | the BUSY answer of a host past maxPerHost counts against that host's own bytes only, never m_load or its bytes (Error{BUSY} once those are used up); on every other path a host has at most an eighth of the answers a minute (maxAnswers / 8) and a site (IPv4 /24, IPv6 /48) a quarter of the answers and of the answer bytes, never less than one host's share; checked before the work | tst_ed3k_router overLimitHostSparesOthers (1315: 15,000 one-record Stores of one host, then another host's search), answerSharesPerHostAndSite (1340 host, 1342 site), siteSharesOfBytesAndChecks (1391 bytes) |
| N2 a Store applied, then Error{BUSY} | whether an answer fits is asked once, before the work; a Store that was applied is always answered with its results (the next one is refused before any work) | appliedStoreAnswered (1536) |
| N3 a displaced CLAIM zone and the 64 refused zones | the same trim as on a refusal (trimRefused), the zone just displaced kept | tst_ed3k_kinds displacedZonesTrimmed (1150) |
| N4 r* per host, not per site | a site has a quarter of the records offered a minute by all hosts (never less than one host's bound); only what the host and then its site were still allowed counts further up. The signature checks likewise: a site a quarter of maxVerifies, never less than a host | siteShareOfRecords (1520), siteSharesOfBytesAndChecks (1371 checks) |
| N5 accept() wrote the old stream's Block rest uncounted | counted as finishBlock counts (countWritten: traffic, file bytes, the slot) | tst_ed3k_queue switchingFilesFinishesTheBlock (980) |

### Third fix round (our reviewer, after ed9ec8d)
| finding | done | test (failing line without the fix) |
|---|---|---|
| M1 kind NONE with a search or a store counted before the checks | 10.3 step 3 at 523e20a: "`kind = NONE` with `search` or `store` → contacts only", so such a request is routing and never an answer about records. An answer now counts only once admit() let it in: admit() is the one place that checks what the node, the host and its site may still have and takes the answer's place in the minute; send() adds the bytes of an admitted answer and nothing else counts, so no path can count an answer the checks did not see | tst_ed3k_router kindNoneIsRouting (1427: 20 hosts of one site, 100 kind-NONE searches each, then another site's search) |
| L1 sender limits answered Error{BUSY} | a sender over its share (host or site) gets BUSY for every record of a Store (10.3, 10.8 "sender over its request rate"), in the answer a responsible node gives: contacts, `load`, `spill`; a search Error{BUSY}. The node as a whole out of room (all answers, all bytes) stays Error{BUSY}. Such BUSY answers, and those of a host past its requests, count against that host's own allowance only (Error{BUSY} once it is used up) | senderLimitsBusyPerRecord (1463) |
| L2 the bytes of an applied Store may pass the bounds | accepted: the fit is asked before the work, and the answer of a Store that was applied is always sent, so the bounds can be passed by that one answer; the next request is refused before any work | |
| L3 PROBEs per target site | 15 a minute per target site (/24, /48), within the 60 in all | proberSiteBound (704) |
| L4 a site's floor | every site share is at least two hosts' (answers, answer bytes, records, signature checks), so at the budget floor (256 KiB a minute) a site has 128 KiB and a host 64 KiB. These shares and bounds are local policy (10.3), not protocol | siteFloorTwoHosts (1484) |

Review of the merged kinds code (before it went in): the spill of these kinds now lasts the kind's lifetime as for
KEYWORD (`noteLimits` 364), and a refused CLAIM zone remembers at most 255 sites (only so many count;
`claimRules` 1108). Everything they hold is counted in the store's records and bytes and the per host and site
bounds; checks that cost CPU (signatures, up to 6 for a joint HEAD) each pass the store's signature budget.

### What a storing node cannot check
- The targets of NOTE, MEMBER, ANON, LIVE, SUB, FRIEND and MAIL: hashes of data the node never sees.
- What MEMBER, ALIAS and CLAIM claim (that a set exists, that an alias matches the root, that a zone owns a name):
  site counts, and the readers, decide.
- FRIEND, MAIL and HIDDEN contents: sealed.
- Readers' rules: the PART set rules, the NAME floor and revocations.

### 14, coexistence with eD2K (OPTIONAL)
Section 14 is OPTIONAL, for a client speaking both protocols. OctoMX speaks both, through two separate plugins,
and does neither part of 14 yet:
- 14.2, our own user hash: OctoMX does not derive its eD2K user hash from its ed3k node ID. 14.2 "Costs" allows a
  non-derived hash ("A client that must not be recognised as ed3k node on eD2K keeps a non-derived user hash"),
  and lists what deriving costs: credits at other peers are lost once, and the two identities become linkable, so
  the user should be told first. We keep the eD2K hash as it is while ed3k is experimental.
- 14.4, one peer over both networks: its MUST is that a peer reachable over both protocols is used over ed3k only,
  matched by the peer's derived user hash (14.2) against its node ID. OctoMX does not match peers: the download
  engine cannot tell which eD2K source is which ed3k node, so it may use one peer over eD2K and ed3k at the same
  time, for the same file. That costs the peer two connections and two queue places; no data is wrong, every
  block is checked under its own hash.
- Planned, not built: recognising a peer's derived hash is small and safe (a pure check of the two bytes of 14.2
  on the user hash an eD2K source already carries). Preferring ed3k then needs one hook of the download engine:
  before it dials an eD2K source whose hash is derived, it asks the ed3k plugin whether a node whose ID starts
  with those 12 bytes is connected or holds a queue place or slot, and if so does not dial it.

## Not done
- IPv6 (the socket is IPv4 only); serving partly downloaded files; source exchange between peers; coexistence with
  eD2K (14.2 and 14.4, above); publishing or searching the kinds beyond SOURCE and KEYWORD (a router stores them for
  others); the optional extensions as a client; credits, market and the hoster proxy of the draft.
- Records are not kept over a restart; the level of a file at an index node starts at 0 again after one.
- The operating system is not told that OctoMX opens `ed3k:` links (opened from the command line, pasted or typed
  they work).
- Not seen live: an upload to another client, a punch through a real router, publishing.

## Your review, item by item
Spec read for every item: Protocol.md (checked again at 523e20a for the second audit), extensions/ip-diversity.md,
extensions/bootstrap.md, extensions/torrent.md (section 7, links), proto/ed3k.proto. Every fix has a test that failed
with the fix taken out again (the file edited back, built, the one test run); the line it failed at in that run is in brackets.

| review item | done | test (failing line without the fix) |
|---|---|---|
| bug 1: recheck, BUSY retry_after, SlotOffer | recheck 0 stays, 1800 to 14400 comes back then (1..1799 read as 1800), BUSY waits retry_after (0 = 60 s, above 24 h = 24 h); a SlotOffer is answered with a FileRequest on its exchange, NOT_FOUND when nothing more is wanted, DENIED when not queued (second audit: answered at once, parked at most 10 s) | tst_ed3k_queue comesBackAtRecheck (222), busyRetryAfter (253), slotOffer (277) |
| bug 2: 4 h rule lost | the avoid list lives in the plugin (SourceHub), not in the file's values, and is kept in `ed3k/avoid.txt` (wall clock) | avoidedSourceIsRemembered (364, after a restart; that the engine deleting the source no longer matters follows from where the list lives) |
| bug 3: a bad first block | before a block passed: size and values dropped, nothing counted, the sender and every source of the values avoided 4 h; blocks that arrived meanwhile wait for values, not judged against none | badFirstBlockSparesHonestSources (409 honest source blamed, 404 value source not avoided) |
| bug 6: one stream per download | one file stream per uploader: the downloads at one uploader take turns; a stream with nothing asked for 5 s gives the uploader to a download waiting for it | oneStreamPerUploader (318), tst_ed3k_network publishSearchDownload (83) |
| bug 7: uploader loses places | a lost connection, ping timeout or refusal keeps the place 30 min after the loss; a slot holder whose stream closes keeps the slot 30 s | uploaderKeepsPlaces (447 place, 452 slot) |
| bug 8: post-quantum group | X25519 only (`SSL_CTX_set1_groups_list`) | tst_ed3k_transport connectAndTransfer (90, the group was X25519MLKEM768) |
| 12.3 compressed blocks, raw=true | BlockRequest.raw no longer set; a Block with `plain` is decoded (zstd profile of 5.3), a wrong length or dictionary is a protocol fault | compressedBlocks (741) |
| 12 ratio rule | below 20 KiB/s upload limit, file bytes in at most 3, 4 or 5 times the limit | ratioRule (776) |
| 10.2 offline, sleep, refresh, bare connect | offline after 2 min without a connection or datagram while attempts at 4 sites failed (nothing counts then, the failures since the last sign are void); a resume from sleep (timer more than 2 min late) voids earlier failures; a second failure with no sign of the network since the first is held; afterwards every bucket and contact is looked at within 5 min; refresh sends a KadRequest; only a KadAnswer resets the count, an Error neither counts nor resets | tst_ed3k_network offlineAndSleep (297, 304, 313), maintenanceAsks (374) |
| 9.2 address moved | within 10 min after a local signal (end of offline, resume from sleep), the 3 newest reports from 3 sites naming one new endpoint move the adopted one | addressMoved (618) |
| 4.6 256 open per site | 64 per host and 256 per site, closed BUSY | openConnectionsPerSite (633) |
| 11 per-site bound over all targets (bug 4, index side) | records counted per publisher host and site over all targets and kinds (beyond: REJECTED), all records together (beyond: BUSY); bounds are local policy: 20,000 per host, 50,000 per site, 1,000,000 in all. Done here since it was a MUST in Step 1's list; the other index items (bugs 5, 10, 11's index items, 10.8) wait for Step 2 | indexBoundOverAllTargets (411, 414) |
| links | `ed3k:file` read strictly (13.2: scheme in any case, kind and names case-sensitive, b3 base32 with the padding and spare-bit rules, sz decimal without sign or leading zero, repeated b3/sz/dn/ed2k invalid) and written as the template; plain files get no magnet (second audit: the `xs` and `xt=urn:blake3:` forms are no longer written); `xt=urn:blake3:`, `xs`, `b3=` and `sz=` in magnets are read; a search hit's link is the `ed3k:file` link; the link is taken wherever magnet and ed2k links are (download request, search box, paste, open with, macOS URL event) | fileLinks (447 without the dispatch, 469 without the spare-bit check) |
| bug 9 IPv6 | the socket is IPv4 only: the plugin refuses a socket of another family, datagrams from IPv6 addresses are not read, so the IPv6 paths of Punch and of the reach classes cannot run | ipv4Only (595) |
| bug 11, client items | store verdicts: a store is judged over answers other than BUSY and DECLINED, REJECTED and OLDER count (source: stored, keyword: 20 h), BUSY alone again in 10 min, a batch target answered REJECTED or OLDER needs no lookup of its own; one index node asked beside the walk, its contacts filtered as any answer; a keyword with more than 256 files goes in several Stores; a Peer with an endpoint or relay that is not acceptable is dropped whole (10.3, the checks of `sources` in a KadAnswer); a node link with two `ep` of one family is invalid; a node list with `nodes6` not n x 34 B or a signature of algorithm 0 is refused; a contact removed for a Hello without ROUTER keeps other node IDs of its host out 1 h; before an endpoint is adopted the routing ID is that of the endpoint the first router dialled saw | storeVerdicts (411, 406), peersTableAndParts (426, 465, 472), nodeList (268, 269), links (673); the routing ID before adoption has no test (a loopback test node adopts its address at once) |
| bug 11, index items | done in Step 2, see below | |
| bug 11, word splitting and Qt's Unicode tables | not changed: the words match Python on Unicode 15.1 here (vectors); a Qt with older tables would differ, noted | |
| bug 12, transfer | uploader: an unreadable block, or one not read within 45 s, clears its piece from `have` (FileStatus at once), its ranges are no longer outstanding, the stream stays, read again after 10 min; the block being read counts as outstanding; more than 16 ranges DENIED, also above 64 in one request; BadBlock only for a block sent to that peer on that stream in the last 10 min, once per block and hour, 16 per peer and day, read and hashed off the main thread, never answered. Downloader: HashRequest 30 s, no further HashRequest on that stream after a timeout, NOT_FOUND or BUSY; only block bytes are progress, own throttle time not counted | uploaderReadsAndBadBlocks (594, 609, 617, 626, 635), hashesAndStall (663, 674, 689) |
| bug 13, transport | an exchange ending inside a frame header closes the connection PROTOCOL, a body longer than the bytes left after half-close is answered MALFORMED; a zstd frame naming a dictionary is UNSUPPORTED; Hello.agent cut to 64 bytes of whole characters; ReachTest: as A up to 3 routers, 3 s each; as asker the sites take turns, a test that asked no prober is retried after 30 s doubling to 60 min, a new address or local signal tests again at once | cutFrames (523), tst_ed3k_vectors frames (319, 334), reachTests (427, 429, 432, 436) |
| "Never sets ROUTER", prober B, router relay | done in Step 2, see below | |
| §10.8 load/spill, going down a level on FULL | done in Step 2, see below | |

Review points that did not match the spec were not changed as written; they were asked of the authors, and their
answers are in "Second audit (spec 523e20a)" at the top.

## Router mode and the index node items
Every fix has a test that failed with it taken out (line of that run in brackets). Tests: tests/ed3k/tst_ed3k_router.cpp
unless named.

| item | done | test |
|---|---|---|
| 2 ROUTER | set in Hello only while the setting is on and the node is open (see below); a router keeps records of every kind of version 1 (second audit) and answers lookups for the targets it is responsible for | relaySlotsAndClosedRouter (222), publishAndSearchAtARouter (276), tst_ed3k_core everySettingHasItsEffect (87) |
| 9.4 router relay | a router serves 16 leaves, one slot per leaf ID, 2 per host and 4 per site; full: BUSY (retry 60) and RELAY cleared in Hello until a slot is free; punching goes through it | routerRole (145), relaySlotsAndClosedRouter (222) |
| 9.3 prober B | a router sends one PROBE to the endpoint A names, 2 per target address a minute, 60 in all; not a router (or lost reachability): ok=false | routerRole (111, 118, 149) |
| 10.3 responsibility | fewer than K=10 table contacts closer to the target than the own routing ID; a leaf and a closed router are responsible for nothing | responsibility (259), routerRole (149) |
| bug 11 index items, 10.3 order | level above 15: a KEYWORD search is answered as not responsible, a KEYWORD store REJECTED, other kinds ignore the level; over the rate per host and kind a store gets BUSY per record and a search Error BUSY; per host 600 a minute; the counters end per key and minute, many hosts wipe nothing; `ext` empty with `exts` set never matches a name without extension | answersOfARouter (268, 322, 331), rateCounter (646), loadSpillAndBounds (602) |
| 10.3 declining | second audit: a whole kind only by the operator setting `ed3k/declineKinds` (DECLINED for each record, MALFORMED with none); by default every kind is stored | answersOfARouter, tst_ed3k_kinds declinedByConfiguration |
| bug 5 paging | records ordered by H("ed3k v1 page", salt, root, publisher key), sources by H(.., salt, node ID), a random salt per node replaced every 24 h | pagingBySalt (366, 390) |
| bug 10 store rules (10.8) | a Store with signer never replaces another publisher of another site (REJECTED); a renewal from a new site or host counts there and is REJECTED at that limit, the held record stays | storeRules (408, 417, 425) |
| bug 4 per-site bound | done in Step 1 for the index node, now also with the router's bounds and a byte bound (BUSY) | loadSpillAndBounds (602), tst_ed3k_network indexBoundOverAllTargets |
| 10.8 load and spill | `load` = files x 100 / level size in every KEYWORD answer (also contacts only); a new file at a full level gets FULL, a held one is renewed; `spill` while a FULL was answered within the kind's record lifetime (7 days keyword since the second audit, 5 h source) | answersOfARouter (411), loadSpillAndBounds (602) |
| 11 with keyword-load.md 3, 4: levels | the publisher stores on Kad at level 0, and at the index node by a level per file and keyword: a refresh tries one level up first, STORED or OLDER place it, FULL moves it down (up to 15), BUSY, REJECTED and DECLINED leave it; a search follows `spill` from an index node to the next level | levelsAtTheIndexNode (513, 526) |
| own load | caps of records, bytes and answers a minute, listed below | answersOfARouter (411), loadSpillAndBounds (602) |

Load limits (local policy; 10.8 and 11 leave the numbers to the node):
- a router: 40,000 records, 32 MiB of records as they take the heap, 1,000 records per publisher host, 2,500 per
  site; an index node: 1,000,000, 1 GiB, 20,000 and 50,000. Per target: 8 hosts and 32 sites per file's sources,
  10,000 sources, 1000 files per key, 2000 per site, 3 records per file, level size 100,000. Second audit: a site
  holding records adds one only while it holds less than 1/16 of the room left (records and bytes); the other kinds'
  own bounds are in `ed3k_kinds.h`.
- answers: 600 requests a minute per host (then Error BUSY 60; a Store BUSY per record), 300 a minute per host and kind and 600 records a
  minute per host and 30,000 records a minute from all hosts (index node 300,000) (stores: BUSY per record,
  searches: Error BUSY), 3,000 signature checks a minute in all (index
  node 6,000 records per host, 30,000 checks), 12,000 answers a minute (index node 120,000); record answers take at
  most a fifth of the user's upload limit a minute (at least 256 KiB; no limit: 4 MiB, an index node half of the
  limit or 256 MiB), one host an eighth of that (at least 64 KiB); then Error BUSY 30. Answers with contacts only
  are never refused for it, and count in none of it.
- relays: 16 leaves (9.4 asks at least 1, SHOULD 8), 2 per host, 4 per site; PROBEs as B: 20 reach tests a minute
  per asking host, 2 PROBEs per target address per minute, 60 a minute in all.

ROUTER: set in Hello while the setting is on and the node's NAT class is open (9.2: PROBEs from two sites or two
connections nobody asked for; in a named test network a private address counts as open). When it is lost, new
connections see no ROUTER and no RELAY, the node is responsible for nothing, refuses Relay as UNSUPPORTED and answers a
reach test as B with ok=false; held relay slots stay with their connections. The setting "Act as an ed3k router" is on
by default, on the ed3k settings page with a tool tip, in the settings registry test, and restarts the node when
changed.

Spec notes and limits of Step 2:
- (second audit) NOTE and the kinds of the extensions are stored at a ROUTER; an index node that is no router
  answers them as not responsible.
- records are not kept over a restart; an index node does not keep sources past their lifetime.
- keyword-load.md 3 at the index node only (Kad has level 0): the level per file and keyword lives while OctoMX runs;
  after a restart a file starts at level 0 again and moves down at the first FULL.
- a search follows `spill` only on an index node connection (CapIndex), one level per answer, up to 15.
- word splitting depends on Qt's Unicode tables (noted in Step 1).

