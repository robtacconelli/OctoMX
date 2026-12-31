// SPDX-License-Identifier: GPL-3.0-or-later
// [limit-616] Uploads of several networks under the core's one upload limit: an uploader of each network (the real
// plugin, the core's CoreRateLimiter given to it) and downloaders of the test on 127.0.0.1 that speak to it the way
// other programs do. Each network in its own file (fx_*.cpp): their test helpers have names in common.
#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtNetwork/QAbstractSocket>
#include <QtNetwork/QHostAddress>

#include <functional>
#include <memory>
#include <utility>

#include "mx/plugin.h"
#include "mx/upload_slots.h"

namespace uplimit {

// a downloader that is exempt from the limit (a LAN peer) connects from this address; the test's limiter says so
inline QHostAddress exemptAddress() { return QHostAddress(QStringLiteral("127.0.0.2")); }

struct DownOpts {
    qint64 slowBps = 0;       // reads at most this many bytes a second (0: everything at once)
    bool exempt = false;      // from exemptAddress()
    int torrent = 0;          // BitTorrent: which of the uploader's torrents
    bool external = false;    // eD2k: a client outside the test (a real aMule), measured from its upload row
    // [ed2kslots-617] eD2k: ms after its slot was granted (the first data) at which the downloader stops reading (its
    // connection stays open, its socket's buffers small: our side fills up), reads again, stops asking for blocks
    // (-1: never)
    qint64 stopReadAfterMs = -1;
    qint64 readAgainAfterMs = -1;
    qint64 stopAskAfterMs = -1;
    // [ed2kslots-617] r2 eD2k: with slowBps, ms after its first data from which it reads everything (-1: never)
    qint64 fastAfterMs = -1;
    // [ed2kslots-617] r2 eD2k: one block asked at a time, the next that many ms after the last ask (-1: 3 blocks ahead)
    qint64 askEveryMs = -1;
    // [upwin-617] eD2k: when it asks again (third_party/src/reference: amule/src/DownloadClient.cpp SendBlockRequests
    // and ProcessBlockPacket, emule/DownloadClient.cpp the same): as each block ends, up to 3 asked (aMule, the
    // default); when fewer than 2 are still asked, up to 3 (eMule); one at a time, the next as it ends (eMule near a
    // file's end on a slow source); 3, the next 3 once all ended (aMule among aMules, its VBT requests); [upwin-617] r2
    // Padded: as each block ends, a request of its new blocks filled up to 3 with those still on their way (eMule asking
    // a client it does not take for an eMule: emule/DownloadClient.cpp SendBlockRequests, listToRequest), so near the
    // end (askBlocks) a request with no new block at all
    enum class Ask { EachBlock, TwoOfThree, OneAtATime, AllEnded, Padded };
    Ask ask = Ask::EachBlock;
    int askBlocks = 0;   // [upwin-617] r2 eD2k: the blocks it asks for in all, then none new (0: no end)
    // [rev-upwin] eD2k: the size of each block it asks for (0: EMBLOCKSIZE); its last request sent again that often,
    // whether or not it read (-1: never)
    qint64 askBytes = 0;
    qint64 reaskEveryMs = -1;
    // [stall-618] r2 Gnutella: first only that many bytes of its file, read at firstFileBps; then, once all of them came,
    // the next file of the uploader on the same connection (kept alive), read at slowBps (0: the whole file at once)
    qint64 firstFileBytes = 0, firstFileBps = 0;
    // [i69b-618] eD2k: reads in bursts, burstBytes at once every burstEveryMs (its socket's buffers as one that stops
    // reading: what it does not read meanwhile waits in them and with the uploader); -1: not in bursts
    qint64 burstBytes = 0, burstEveryMs = -1;
};

// one download from the uploader = one upload there
class Down {
public:
    virtual ~Down() = default;
    virtual qint64 got() = 0;   // file bytes received so far
    // [ed2kslots-617] r2 the bytes that reached the downloader's computer and wait there unread (its socket's buffers,
    // Qt's and the system's); -1: not known
    virtual qint64 unread() { return -1; }
    // [mac-617] its socket to the uploader (nullptr: none, or not a socket of the test); the bytes it read from it, all of
    // the stream (-1: not counted, got() stands for it); internetSegmentsConnected()'s answer for it
    virtual QAbstractSocket *readerSocket() { return nullptr; }
    virtual qint64 wireRead() { return -1; }
    int segmentsErrno = -1;
};

// [ed2kslots-617] r2 the bytes in the system's receive queue of a socket (FIONREAD)
qint64 kernelUnread(qintptr fd);
// [ed2kslots-617] r2 a downloader's socket (bound, not connected) gets the segments of an internet line (1400 bytes; not
// on Windows). On the loopback's 64 KiB segments the uploader's system starts a connection with a send buffer of 2.6 MB
// (ten segments, twice): a slow downloader had all it asked for (eMule: 3 blocks of 180 KiB) charged to the limit in its
// first seconds, which no internet line does (there: about 46 KiB to start, grown only while the line takes more)
void internetSegments(QAbstractSocket &s);
// [mac-617] macOS: the segments of an internet line set on a downloader's socket once it is connected, before any file
// data (XNU takes TCP_MAXSEG only up to the segment size it has: before the connection its default of 512, so
// internetSegments() does nothing there). 0: set, else the errno of the refusal; -1: not tried (not macOS, or
// MX_UPLIMIT_UNTOLD)
int internetSegmentsConnected(QAbstractSocket &s);
// [mac-617] macOS: the receive buffer of the connections a listening socket of the test accepts (XNU copies it to each),
// so that it is in place from the first segment; nothing elsewhere
void receiveBufferForAccepted(qintptr listeningFd, int bytes);
// [mac-617] what a connected socket really got: its segment size (TCP_MAXSEG; not on Windows), receive and send buffers
QString socketFacts(qintptr fd);
// [mac-617] macOS: the bytes in a socket's receive queue by SO_NREAD (-1 elsewhere)
qint64 systemNread(qintptr fd);
// [upwin-617] whether internetSegments() can: not on Windows (a segment size is read there, not set: Wine refuses
// TCP_MAXSEG with WSAENOPROTOOPT), nor with MX_UPLIMIT_UNTOLD (the rows as under Wine). Without, the uploader's system
// takes all an eD2k client asked for (3 blocks, 540 KiB) at once on the loopback, whatever the client reads
bool internetSegmentsWork();
// [mac-617] macOS: why a slow reader is not faithful here (the loopback's segments above its window), empty when it is
QString loopbackTooCoarse();
// [upwin-617] what the system takes from an uploader in front of a downloader that stopped reading (its receive buffer
// as the fakes': 128 KiB for one that stops, 16 KiB for a slow one), beyond what reached the downloader: what the
// uploader's system holds unsent. Where the system tells nothing of it (mx::systemTellsNothing) no network sees it:
// Windows' dynamic send buffering keeps it near the ideal send backlog (tens of KiB on a home line), Wine's Linux
// sockets grow it to megabytes on the loopback
qint64 systemHoldsForAStoppedReader(int receiveBuffer = 131072);
// [upwin-617] asks the system once what waits in a connected socket (mx::systemUnsent), so that
// mx::systemTellsNothing() is known before a row's first connection (on Windows it is learnt from the first answer)
void learnWhetherSystemTells();

// the uploader of one network and its downloaders (owned by it)
class Side {
public:
    virtual ~Side() = default;
    virtual const char *name() const = 0;
    virtual bool start(mx::RateLimiter *lim, const QString &dir, int nSlots) = 0;
    virtual Down *add(const DownOpts &o) = 0;   // nullptr: could not start it
    virtual mx::Settings *settings() = 0;       // the uploader's settings
    mx::UploadSlots *pool = nullptr;            // [limit-616] r2 the shared upload slots (set before start; eD2k, Gnutella)
    // [ed2kslots-617] the uploader's log lines since start(), with the ms since start() (eD2k; r2 Gnutella, Soulseek,
    // the OctoMX network)
    QList<std::pair<qint64, QString>> log;
    std::function<void(const QString &)> onLog;   // [ed2kslots-617] r2 called with each line as the uploader logs it
    // [ed2kslots-617] r2 the window and the first hold of the rule of mx/upload_stall.h (Gnutella, Soulseek, the OctoMX
    // network; before start())
    virtual void stallTimes(qint64 windowMs, qint64 holdMs) { Q_UNUSED(windowMs) Q_UNUSED(holdMs) }
    // [ed2kslots-617] r2 a download of this side that lost its slot asks again, as the programs do; its answer
    // (Gnutella: the HTTP status, Soulseek: 1 when its file is queued again at the uploader, the OctoMX network: 1 when
    // its request is queued). -1: not here
    virtual int askAgain(Down *d) { Q_UNUSED(d) return -1; }
    // [ed2kslots-617] r3 of each upload with a slot (Gnutella, Soulseek, the OctoMX network): the time between the rule's
    // samples since its slot and how much of it the rule booked to the link (mx::StallWatch); empty: not here
    virtual QList<std::pair<qint64, qint64>> linkBooking() { return {}; }
    // [mac-617] the uploader's socket to that downloader: by default the socket under uploaderRoot() whose ports are the
    // downloader's the other way round; what it handed to its socket and what it counts as taken (eD2k; -1 elsewhere)
    virtual QObject *uploaderRoot() { return nullptr; }
    virtual QAbstractSocket *uploaderSocket(Down *d);
    virtual void uploaderCounts(Down *d, qint64 *handed, qint64 *taken) { Q_UNUSED(d) *handed = *taken = -1; }
};

// [mac-617] one look at a download's connection on both ends (-1: not known). The uploader's: what it handed to its
// socket, Qt's buffer, the system's send queue as it tells it (mx::systemUnsent), what it counts as taken; on macOS its
// TCP_CONNECTION_INFO (send window, segment size, send buffer bytes). The downloader's: what it read (all of the stream;
// else its file bytes), Qt's buffer, the system's receive queue (FIONREAD; macOS also SO_NREAD), its receive buffer
// (SO_RCVBUF) and segment size (TCP_MAXSEG) read back, on macOS its receive window
struct WireSample {
    qint64 at = 0;
    qint64 handed = -1, backlog = -1, told = -1, taken = -1, sndWnd = -1, sndMss = -1, sndBytes = -1;
    qint64 read = -1, avail = -1, kernel = -1, nread = -1, rcvbuf = -1, mss = -1, rcvWnd = -1;
};
WireSample sampleWire(Side *side, Down *d, qint64 at);
// [mac-617] the samples of a download every `ms` while it lives (the times of `clock`, or of its own from now)
class WireWatch : public QObject {
public:
    WireWatch(Side *side, Down *d, int ms, const QElapsedTimer *clock = nullptr);
    QList<WireSample> samples;
    // one line, pass or fail: the largest receive buffer and receive queue seen, the segment size read back and the
    // answer of its set (Down::segmentsErrno), and how far what the uploader counts as taken was from what reached the
    // downloader (eD2k): within a segment the measure is right; else which way it is wrong
    QString summary() const;
    void print(const char *tag) const;   // every sample, compactly (for a failure)

private:
    Side *m_side;
    Down *m_down;
    QElapsedTimer m_own;
    const QElapsedTimer *m_clock;
    QTimer m_tick;
};

// [ed2kslots-617] eD2k's upload times (UploadManager: no request for, the hold after it, no data taken for, the hold
// after it); restored by ed2kUploadTimes(-1, ...) to the program's
void ed2kUploadTimes(qint64 noRequestMs, qint64 noRequestHoldMs, qint64 stallMs, qint64 stallHoldMs);
// [ed2kslots-617] r2 eD2k: the bytes in the uploader's socket buffer (Qt's) of the connection to that downloader (-1:
// none); that connection made the Kad buddy link (kept open); the OP_OUTOFPARTREQS that downloader read; whether its
// connection is still open
qint64 ed2kSocketBacklog(Side *side, Down *d);
// [upwin-617] eD2k: each read of the uploader's library waits this long (a slow disk)
void ed2kReadDelay(Side *side, int ms);
// [ed2kslots-617] r2 eD2k: what the uploader's connection to that downloader counts as taken by it, and as not taken
// yet (its socket buffer and the system's queue); -1: no connection
qint64 ed2kTaken(Side *side, Down *d);
qint64 ed2kUnsent(Side *side, Down *d);
// [ed2kslots-617] r3 eD2k: the time the uploader's connection to it booked to what its data waited for (the limit, the
// socket, a request), in all; -1: no connection
qint64 ed2kBookedMs(Side *side, Down *d);
// [mac-617] socketFacts() of that downloader's socket and of the uploader's connection to it
QString ed2kSocketFacts(Side *side, Down *d);
bool ed2kKeepOpen(Side *side, Down *d);
int ed2kOutOfParts(Down *d);
bool ed2kConnected(Down *d);
// [ed2kslots-617] r2 the uploader's connection to it is open (a slow downloader sees the close only after what waits)
bool ed2kUploaderOpen(Side *side, Down *d);
// [mac-617] an eD2k downloader asks for nothing more from now on (as DownOpts::stopAskAfterMs, decided later)
void ed2kStopAsking(Down *d);

std::unique_ptr<Side> makeEd2k();
std::unique_ptr<Side> makeGnutella();
std::unique_ptr<Side> makeSoulseek();
std::unique_ptr<Side> makeEd3k();
std::unique_ptr<Side> makeOverlay();
std::unique_ptr<Side> makeBt(int torrents);
int btUploadFlows(int withRequests, int unchoked);   // [limit-616] r2 mx::bt::Worker::uploadFlows
qint64 btSentTo(Down *d);   // [limit-617] r3 what BitTorrent's seeder sent this downloader (its libtorrent, now); -1: not one
void btHoldReports(qint64 ms);   // [limit-617] r4 from now, for ms: every BitTorrent downloader's got() says what it said first (late reports)

} // namespace uplimit
