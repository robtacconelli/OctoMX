// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: libtorrent session worker (runs in its own thread).
#include "bt_worker.h"
#include "mx/background.h"
#include "mx/seed_limit.h"
#include "bt_i2p.h"
#include "bt_pacing.h"
#include "bt_pad.h"               // [small-611]
#include "bt_rename.h"            // [iss-12]
#include "mx/download_order.h"   // [dl-1]
#include "mx/durable_file.h"     // [safe-1]
#include "mx/file_fate.h"      // [seed-611] folderNames, readWhole
#include "mx/log_text.h"
#include "mx/ui_text.h"

#include <QtCore/QCryptographicHash>   // [readd-617] r8
#include <QtCore/QDir>
#include <cerrno>
#include <climits>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <future>
#include <limits>
#include <thread>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QtEndian>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QRandomGenerator>
#include <QtCore/QScopeGuard>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtCore/QUrl>

#include "mx/file_identity.h"
#include "mx/file_names.h"   // [readd-617] r3 renameBack

#include <libtorrent/alert_types.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/operations.hpp>
#include <libtorrent/socket_type.hpp>
#include <libtorrent/announce_entry.hpp>
#include <libtorrent/bdecode.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/hasher.hpp>
#include <libtorrent/ip_filter.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/peer_class.hpp>
#include <libtorrent/peer_info.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session.hpp>
#include <boost/asio/post.hpp>   // [readd-617] r4 tests (testLetKeptGo)
#include <libtorrent/session_params.hpp>
#include <libtorrent/session_stats.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/version.hpp>
#include <libtorrent/write_resume_data.hpp>

#ifndef Q_OS_WIN
#include <fcntl.h>
#include <unistd.h>
#endif

namespace mx {
namespace bt {

namespace {

constexpr lt::status_flags_t kStatusFlags = lt::torrent_handle::query_pieces | lt::torrent_handle::query_name
                                            | lt::torrent_handle::query_save_path;

QString qs(const std::string &s) { return QString::fromStdString(s); }

// [eng-1] a key of OctoMX's own in the resume data writeResume() writes (libtorrent ignores it, and drops it when it is
// read and written again): this resume data claims only pieces whose files were synced first. Resume data without
// it (written by 5.2 to 5.5, which synced nothing, by a later version before 6.01, or at the add) is not trusted:
// every file is synced once at the next save, as before 6.01
constexpr char kSyncedKey[] = "octomx-synced";

// [i2p-616] how long after a reopen the user made a failing i2p acceptor or SAM session is that reopen's doing
constexpr qint64 kI2pUserReopenGraceMs = 20000;

bool resumeSyncedMark(const QByteArray &resume)
{
    lt::error_code ec;
    const lt::bdecode_node n = lt::bdecode(lt::span<char const>(resume.constData(), resume.size()), ec);
    return !ec && n.type() == lt::bdecode_node::dict_t && n.dict_find_int_value(kSyncedKey, 0) == 1;
}

QString sessionFile(const QString &dataDir) { return dataDir + QStringLiteral("/session.dat"); }
QString recordFile(const QString &dataDir, const QString &id) { return Worker::torrentsDir(dataDir) + QLatin1Char('/') + id + QStringLiteral(".json"); }
QString resumeFile(const QString &dataDir, const QString &id) { return Worker::torrentsDir(dataDir) + QLatin1Char('/') + id + QStringLiteral(".fastresume"); }
QString seedUploadsFile(const QString &dataDir) { return dataDir + QStringLiteral("/seed-uploads.json"); }
QString torrentFile(const QString &dataDir, const QString &id) { return Worker::torrentsDir(dataDir) + QLatin1Char('/') + id + QStringLiteral(".torrent"); }

QByteArray toBytes(const std::vector<char> &v) { return QByteArray(v.data(), int(v.size())); }

bool isChecking(lt::torrent_status::state_t s)
{
    return s == lt::torrent_status::checking_files || s == lt::torrent_status::checking_resume_data;
}

bool needSave(const lt::torrent_status &st) { return st.need_save_resume_data != lt::resume_data_flags_t{}; }

// [safe-1] the files of a torrent on disk (pad files excluded)
QStringList payloadFiles(const lt::torrent_info &ti, const QMap<int, QString> &names, const std::string &savePath)
{
    QStringList out;
    const lt::file_storage &fs = ti.layout();
    for (const lt::file_index_t i : fs.file_range())
        if (!(fs.file_flags(i) & lt::file_storage::flag_pad_file))
            out << QString::fromStdString(diskPath(fs, names, i, savePath));   // [iss-12] renamed files where they are
    return out;
}

// [safe-1] test seam: a finished piece is "written, not synced" for the power cut journal
void notePieceWritten(const lt::torrent_info &ti, const QMap<int, QString> &names, const std::string &savePath, lt::piece_index_t piece)
{
    const lt::file_storage &fs = ti.layout();
    for (const lt::file_slice &s : fs.map_block(piece, 0, fs.piece_size(piece)))
        if (!(fs.file_flags(s.file_index) & lt::file_storage::flag_pad_file))
            durable::noteWritten(QString::fromStdString(diskPath(fs, names, s.file_index, savePath)), s.offset, s.size);
}

} // namespace

// ------------------------------------------------------------------------------------------------
QByteArray v1PieceHashes(const lt::torrent_info &ti)
{
    QByteArray out;
    if (!ti.info_hashes().has_v1() || !ti.is_valid())
        return out;
    const int n = ti.num_pieces();
    out.reserve(n * 20);
    for (int i = 0; i < n; ++i) {
        const lt::sha1_hash h = ti.hash_for_piece(lt::piece_index_t(i));
        out.append(h.data(), int(h.size()));
    }
    return out;
}

// the bytes of a file by the pieces s.have names (full pieces inside the file)
qint64 doneByPieces(const TorrentSnapshot &s, const lt::torrent_info &ti, const TorrentFile &f)
{
    qint64 done = 0;
    if (f.size <= 0 || s.pieceLength <= 0)
        return done;
    const int last = int((f.offset + f.size - 1) / s.pieceLength);
    for (int p = int(f.offset / s.pieceLength); p <= last && p < s.numPieces; ++p) {
        if (!s.have.testBit(p))
            continue;
        const qint64 ps = qint64(p) * s.pieceLength;
        const qint64 pe = qMin<qint64>(ps + ti.piece_size(lt::piece_index_t(p)), ti.total_size());
        done += qMin(pe, f.offset + f.size) - qMax(ps, f.offset);
    }
    return done;
}

TorrentSnapshot snapshotFromParams(const lt::add_torrent_params &atp, const Record &rec)
{
    TorrentSnapshot s;
    s.id = rec.id;
    s.savePath = atp.save_path.empty() ? rec.savePath : qs(atp.save_path);
    s.added = rec.added;
    s.uploadedBytes = atp.total_uploaded;   // [ui-l]
    s.seededPath = rec.seededPath;
    s.seededMtimeMs = rec.seededMtimeMs;   // [seedkeep-617]
    s.i2pMode = rec.i2p;   // [i2p-1]
    s.ranOpenly = !rec.notRun;
    s.noRow = rec.noRow;   // [seed-611]
    s.notShared = rec.notShared;   // [btfix11-618]
    s.isPrivate = atp.ti && atp.ti->is_valid() && atp.ti->priv();
    const auto ti = atp.ti;
    s.name = ti && ti->is_valid() ? qs(ti->name()) : (!atp.name.empty() ? qs(atp.name) : rec.name);
    if (s.name.isEmpty())
        s.name = rec.id;
    const bool userPaused = (atp.flags & lt::torrent_flags::paused) && !(atp.flags & lt::torrent_flags::auto_managed);
    s.paused = userPaused;
    s.seedPaused = rec.seedPaused;   // [iss-5]
    s.state = userPaused ? TransferState::Paused : TransferState::Queued;
    s.statusText = transferStateText(s.state);
    if (rec.startAfter > QDateTime::currentMSecsSinceEpoch())   // [i2p-1]
        s.statusText = MX_TR("Starts at %1: a change to or from I2P waits, so that it is not seen")
                           .arg(outsideText(QDateTime::fromMSecsSinceEpoch(rec.startAfter + 59999).toString(QStringLiteral("HH:mm"))));
    if (ti && ti->is_valid()) {
        s.hasMetadata = true;
        s.pieceLength = ti->piece_length();
        s.numPieces = ti->num_pieces();
        s.have.resize(s.numPieces);
        for (int i = 0; i < s.numPieces && i < int(atp.have_pieces.size()); ++i)
            if (atp.have_pieces[lt::piece_index_t(i)])
                s.have.setBit(i);
        const lt::file_storage &fs = ti->layout();
        for (int i = 0; i < fs.num_files(); ++i) {
            const lt::file_index_t fi(i);
            TorrentFile f;
            f.path = qs(programPath(fs, fi));   // [small-611] a pad file in a ".pad" folder (bt_pad.h)
            f.size = fs.file_size(fi);
            f.offset = fs.file_offset(fi);
            int prio = 4;
            if (fs.pad_file_at(fi))
                prio = 0;
            else if (i < int(atp.file_priorities.size()))
                prio = int(static_cast<std::uint8_t>(atp.file_priorities[std::size_t(i)]));
            else if (atp.flags & lt::torrent_flags::default_dont_download)
                prio = 0;
            f.priority = prio;
            // estimate from the have bitfield (full pieces inside the file)
            f.done = doneByPieces(s, *ti, f);
            if (prio > 0) {
                s.totalSize += f.size;
                s.totalDone += f.done;
            }
            s.files.append(f);
        }
        noteNamesIn(s, ti->layout(), qs(ti->name()), rec.names);   // [iss-12]
    }
    s.namesUntold = rec.namesUntold;   // [readd-617] r6
    return s;
}

// ------------------------------------------------------------------------------------------------
Worker::Worker(QObject *sinkObject, WorkerSink *sink, const QString &dataDir)
    : m_sinkObj(sinkObject), m_sink(sink), m_dataDir(dataDir)
{
}

Worker::~Worker()
{
    cancelProof(QString());   // [btaway-618] round 8: before anything it reads goes
    m_sesMain = nullptr;   // [limit-617] r3
    if (m_ses) {
        m_ses->set_alert_notify([] {});
        lt::session_proxy proxy = m_ses->abort();
        m_ses.reset();
    }
}

#ifdef MX_TEST_HOOKS
QList<Worker::PeerBytes> Worker::peerBytesForTests(const QString &id) const
{
    QList<PeerBytes> out;
    lt::session *ses = m_sesMain.load();
    const QByteArray h = QByteArray::fromHex(id.toLatin1());
    if (!ses || h.size() != 20) return out;
    try {
        const lt::torrent_handle th = ses->find_torrent(lt::sha1_hash(h.constData()));
        if (!th.is_valid()) return out;
        std::vector<lt::peer_info> peers;
        th.get_peer_info(peers);
        auto ep = [](const lt::tcp::endpoint &e) { return endpointString(qs(e.address().to_string()), e.port()); };
        for (const lt::peer_info &pi : peers)
            if (!(pi.flags & (lt::peer_info::connecting | lt::peer_info::handshake)))
                out << PeerBytes{ep(pi.remote_endpoint()), ep(pi.local_endpoint()), pi.total_upload, pi.total_download};
    } catch (const std::exception &) {   // the torrent went away meanwhile
    }
    return out;
}

#endif

void Worker::setUploadFromMainThread(int upBps)   // [limit-617] r4
{
    lt::session *ses = m_sesMain.load();
    if (!ses) return;
    try {
        lt::settings_pack p;
        p.set_int(lt::settings_pack::upload_rate_limit, qMax(0, upBps));
        ses->apply_settings(std::move(p));
    } catch (const std::exception &) {   // the session's own part already ended (it is going away)
        return;
    }
    m_ratesStale = true;   // after the post: a setRateLimits() that runs meanwhile still applies its limits after this one
}

void Worker::pauseNow()   // [limit-617] r4
{
    if (!m_ses) return;
    m_ses->pause();
    (void)m_ses->is_paused();   // a call that waits for libtorrent's thread: the pause above ran there before it
}

void Worker::post(std::function<void()> fn)
{
    QObject *obj = m_sinkObj.data();
    if (!obj)
        return;
    QMetaObject::invokeMethod(obj, std::move(fn), Qt::QueuedConnection);
}

Worker::Torrent *Worker::find(const QString &id)
{
    auto it = m_t.find(id);
    return it == m_t.end() ? nullptr : &it->second;
}

bool Worker::defer(Torrent *t, std::function<void()> op)
{
    if (!t || t->inSession || t->removing)
        return false;
    t->pendingOps.push_back(std::move(op));
    return true;
}

Worker::Torrent *Worker::find(const lt::torrent_handle &h)
{
    auto it = m_byHandle.find(h);
    if (it == m_byHandle.end())
        return nullptr;
    return find(it->second);
}

// [lt-1] 0 (random) and "random ports": a port that works for TCP and UDP, chosen once per start. The
// same port on every address, so the port we tell the router, the trackers and the DHT is the right one
int Worker::listenPortFor(const Config &cfg)
{
    if (!cfg.randomizePorts && cfg.listenPort > 0)
        return cfg.listenPort;
    return pickListenPort(cfg.bindAddresses, cfg.ipv6);
}

// ------------------------------------------------------------------------------------------------ init
void Worker::init(const Config &cfg, const QStringList &userNodes, const QStringList &userTrackers)
{
    m_clock.start();
#ifdef MX_TEST_HOOKS
    // [readd-617] tests: the watchdog of m_leaving sooner, and libtorrent's alerts it waits for taken away (each once)
    if (const int ms = qEnvironmentVariableIntValue("MX_TEST_READD_WATCH_MS"); ms > 0)
        m_leavingWatchMs = ms;
    m_testSwallow = qEnvironmentVariable("MX_TEST_READD_SWALLOW").split(QLatin1Char(','), Qt::SkipEmptyParts);
    // [readd-617] r3: alerts held back until replayHeldForTests (a disk that hangs), a rename that stops after n files.
    // r4: with a held removed alert, libtorrent's torrent kept as a job that never ends would (its handle stays valid); a
    // rename that fails at file n; the end's wait for the steps re-adds wait for, in ms
    m_testHold = qEnvironmentVariable("MX_TEST_READD_HOLD").split(QLatin1Char(','), Qt::SkipEmptyParts);
    m_testKeep = qEnvironmentVariableIsSet("MX_TEST_READD_KEEP");
    if (qEnvironmentVariableIsSet("MX_TEST_READD_STALL_RENAME_AFTER"))
        m_testStallRenameAfter = qEnvironmentVariableIntValue("MX_TEST_READD_STALL_RENAME_AFTER");
    if (qEnvironmentVariableIsSet("MX_TEST_READD_RENAME_FAIL_AT"))
        m_testRenameFailAt = qEnvironmentVariableIntValue("MX_TEST_READD_RENAME_FAIL_AT");
    m_testEndUnsettled = qEnvironmentVariableIsSet("MX_TEST_READD_END_UNSETTLED");
    if (qEnvironmentVariableIsSet("MX_TEST_READD_END_WAIT_MS"))
        m_testEndWaitMs = qEnvironmentVariableIntValue("MX_TEST_READD_END_WAIT_MS");
#endif
    m_cfg = cfg;
    m_userNodes = userNodes;
    m_userTrackers = userTrackers;
    QDir().mkpath(torrentsDir(m_dataDir));
    m_port = listenPortFor(cfg);

    lt::session_params sp;
    const QByteArray state = readFile(sessionFile(m_dataDir));
    if (!state.isEmpty()) {
        try {
            lt::error_code ec;
            lt::bdecode_node n = lt::bdecode(lt::span<char const>(state.constData(), state.size()), ec);
            if (!ec)
                sp = lt::read_session_params(n, lt::session_handle::save_dht_state);
            else
                qCWarning(lcBt) << "session.dat unreadable:" << qs(ec.message());
        } catch (const std::exception &e) {
            qCWarning(lcBt) << "session.dat rejected:" << e.what();
        }
    }
    sp.settings = makeSettingsPack(m_cfg, false, m_port, m_userNodes, m_downBps, m_upBps);
    sp.flags = lt::session::paused;
    m_ses = std::make_unique<lt::session>(std::move(sp));
    m_sesMain = m_ses.get();   // [limit-617] r3
    // [i2p-615] the library with OctoMX's changes (tools/patches): without them this does not link
    // [i2p-615] the level of tools/patches this source needs: another library does not compile or link. [i2p-616] 2,
    // [wt-617] 3 (-webtorrent-bind), [lt4-618] 4 (-trust-points)
    static_assert(OCTOMX_LT_PATCH_LEVEL == 4, "libtorrent must be built with OctoMX's patches of level 4 (tools/build-third-party.sh)");
    qCInfo(lcBt).noquote() << "libtorrent" << QString::fromLatin1(lt::version()) << "with OctoMX's changes, level" << lt::octomx_lt_patch_level();
    m_streamPeersKept = false;   // [str-1] a new session starts with the defaults
    m_heldDialsOff = false;      // [frag-611]
    m_ses->add_extension(makePacingPlugin(m_pacing));   // [bw-2] per-peer queue under a limit
    m_ses->add_extension(makeNamesWaitPlugin(m_namesWait));   // [iss-12] its seeds come back at once after the names
    m_ses->set_alert_notify([this] { scheduleAlerts(); });

    m_idxDhtNodes = lt::find_metric_idx("dht.dht_nodes");
    m_idxRecv = lt::find_metric_idx("net.recv_bytes");
    m_idxSent = lt::find_metric_idx("net.sent_bytes");
    m_idxRecvPayload = lt::find_metric_idx("net.recv_payload_bytes");
    m_idxSentPayload = lt::find_metric_idx("net.sent_payload_bytes");
    m_idxDhtIn = lt::find_metric_idx("dht.dht_bytes_in");
    m_idxDhtOut = lt::find_metric_idx("dht.dht_bytes_out");
    m_idxTrackerIn = lt::find_metric_idx("net.recv_tracker_bytes");
    m_idxTrackerOut = lt::find_metric_idx("net.sent_tracker_bytes");
    m_idxLimDownBytes = lt::find_metric_idx("net.limiter_down_bytes");   // [bw-2]
    m_idxDownPeers = lt::find_metric_idx("peer.num_peers_down_requests");
    m_idxUpPeers = lt::find_metric_idx("peer.num_peers_up_requests");
    m_idxUpUnchoked = lt::find_metric_idx("peer.num_peers_up_unchoked_all");   // [limit-616] r2
    m_idxLimUpBytes = lt::find_metric_idx("net.limiter_up_bytes");
    m_idxIncoming = lt::find_metric_idx("net.has_incoming_connections");
    m_idxDhtMsgIn = lt::find_metric_idx("dht.dht_messages_in");   // [diag-1]
    m_idxDhtDropped = lt::find_metric_idx("dht.dht_messages_in_dropped");   // [iss-47] round 3

    m_tick = new QTimer(this);
    m_tick->setInterval(1000);
    connect(m_tick, &QTimer::timeout, this, &Worker::tick);
    m_tick->start();
    // [bw-2] libtorrent's traffic reaches the shared budget (and the Bandwidth graph) every 100 ms:
    // once a second, its bytes came as one batch, so the graph's samples held 0, 1 or 2 seconds of it
    // and the other networks took the whole limit until the batch was charged, then stopped
    m_statsTimer = new QTimer(this);
    m_statsTimer->setInterval(100);
    m_statsTimer->setTimerType(Qt::PreciseTimer);
    connect(m_statsTimer, &QTimer::timeout, this, [this] { if (m_ses) m_ses->post_session_stats(); });
    m_statsTimer->start();
    m_saveTimer = new QTimer(this);
    m_saveTimer->setInterval(30000);
    connect(m_saveTimer, &QTimer::timeout, this, &Worker::periodicSave);
    m_saveTimer->start();
    m_stateTimer = new QTimer(this);
    m_stateTimer->setInterval(5 * 60000);
    connect(m_stateTimer, &QTimer::timeout, this, &Worker::saveSessionState);
    m_stateTimer->start();

    m_writtenTimer = new QTimer(this);   // [lt-1]
    m_writtenTimer->setSingleShot(true);
    connect(m_writtenTimer, &QTimer::timeout, this, &Worker::checkWritten);

    applyPeerClassFilter();
    if (m_cfg.i2pOnly)
        applyIpFilter();
    loadPersisted();
}

void Worker::loadPersisted()
{
    dropStaleSidecars();   // [frag-611]
    QDir d(torrentsDir(m_dataDir));
    // [seed-611] the records only: <info hash>.json. The notes (rowless.json, unrestorable.json) and any file of another
    // kind are no record (taken for one, a record that "cannot be restored" for 30 days, rowless.json was removed)
    static const QRegularExpression recordName(QStringLiteral("^([0-9a-f]{40}|[0-9a-f]{64})\\.json$"));
    QStringList recs = d.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name).filter(recordName);
    if (const QSet<QString> gone = settleGone(); !gone.isEmpty())   // [readd-617] r7
        recs.erase(std::remove_if(recs.begin(), recs.end(), [&gone](const QString &fn) { return gone.contains(QFileInfo(fn).completeBaseName()); }), recs.end());
    QList<TorrentSnapshot> snaps;
    int loaded = 0;
    const QVariantMap sent = QJsonDocument::fromJson(readFile(seedUploadsFile(m_dataDir))).object().toVariantMap();   // [lt-1]
    for (auto it = sent.cbegin(); it != sent.cend(); ++it)
        m_seedUploads.insert(it.key(), it.value().toLongLong());
    // [iss-9] the records are read side by side: thousands of small files (one per torrent), and with a cold
    // disk cache most of the time goes to waiting for each of them
    QElapsedTimer clock;
    clock.start();
    std::vector<QJsonDocument> docs(std::size_t(recs.size()));
    std::vector<char> unread(std::size_t(recs.size()), 0);   // [seed-611] there, and gave no bytes
    m_recordsListed = folderNames(d.path(), &m_recordNames);   // [seed-611] what is not named here is not there
    {
        const int parts = int(qBound(qsizetype(1), recs.size() / 64, qsizetype(8)));
        std::vector<std::future<void>> readers;
        const QSet<QString> *names = m_recordsListed ? &m_recordNames : nullptr;
        for (int p = 0; p < parts; ++p)
            readers.push_back(std::async(std::launch::async, [&recs, &docs, &unread, &d, names, p, parts] {
                for (qsizetype i = p; i < recs.size(); i += parts) {
                    ReadState st = ReadState::Read;
                    docs[std::size_t(i)] = QJsonDocument::fromJson(readWhole(d.filePath(recs.at(i)), &st, names));
                    unread[std::size_t(i)] = st != ReadState::Read;
                }
            }));
        for (auto &r : readers)
            r.get();
    }
    const qint64 readMs = clock.elapsed();
    loadRowless();   // [seed-611]
    QSet<QString> unreadIds;   // [seed-611] their upload totals stay
    QHash<QString, QString> seedKeys;   // [onepass-618] library seeds: id -> content key
    for (qsizetype i = 0; i < recs.size(); ++i) {
        const QString &fn = recs.at(i);
        const QJsonDocument &doc = docs[std::size_t(i)];
        // [seed-611] a record that is there and cannot be read now (a lock, rights, a virus scanner, an I/O error): not
        // restored at this start and nothing of it touched (its files stay, it is not counted as failed)
        if (unread[std::size_t(i)]) {
            qCWarning(lcBt) << "record" << userText(QFileInfo(fn).completeBaseName()) << "cannot be read now: kept as it is, tried again at the next start";
            unreadIds.insert(QFileInfo(fn).completeBaseName());
            continue;
        }
        Record rec = Record::fromVariant(doc.object().toVariantMap());
        if (rec.id.isEmpty())
            rec.id = QFileInfo(fn).completeBaseName();
        // [seed-611] a copy of a record under another name, the record under its own name there: never restored
        // (the one under its name is the torrent), it goes when it was not written for 30 days (settleUnrestorable())
        if (const QString named = QFileInfo(fn).completeBaseName(); named != rec.id && QFileInfo::exists(recordFile(m_dataDir, rec.id))) {
            qCWarning(lcBt) << "record" << userText(named) << "is a copy of the record of" << rec.id << ": not restored";   // [small-611] a name a copy got
            m_failedNow.insert(named);
            continue;
        }
        readRowless(rec);   // [seed-611]
        if (!rec.seededPath.isEmpty() && !rec.contentKey.isEmpty())   // [onepass-618]
            seedKeys.insert(rec.id, rec.contentKey);
        // [i2p-1] a change to "only over I2P" that a crash or a locked file left half done: the hidden side has it
        // [i2p-616] by the file's existence: also when that record cannot be read now (it stays as it is, [seed-611])
        if (!m_cfg.i2pOnly && hiddenRecordExists(m_dataDir, rec.id)) {
            qCInfo(lcBt) << "torrent" << rec.id.left(8) << "is only used over I2P: its open record is removed";
            deletePersisted(rec.id);
            continue;
        }
        // [iss-9] a shared file seeded as a torrent (bt/seedLibrary): added after init(), a batch at a time
        // (restoreLibraryBatch()). There can be thousands, and the program's start waits for init(): the
        // session listens, and the user's own torrents are back, without waiting for them
        if (doc.isObject() && !rec.seededPath.isEmpty() && !m_cfg.i2pOnly && rec.startAfter <= 0 && !m_libPendingIds.contains(rec.id)) {
            m_libPendingIds.insert(rec.id);
            m_libQueue.push_back(rec);
            continue;
        }
        if (restoreRecord(rec, doc.isObject(), &snaps))
            ++loaded;
    }
    m_libTotal = int(m_libQueue.size());
    m_libDone = 0;
    m_addedInInit = loaded;
    for (auto it = m_seedUploads.begin(); it != m_seedUploads.end();)   // [lt-1] removed since ([iss-9] or still to come)
        it = m_t.count(it.key()) || m_droppedSeeds.contains(it.key()) || m_libPendingIds.contains(it.key()) || unreadIds.contains(it.key())
                 ? std::next(it) : m_seedUploads.erase(it);
    qCInfo(lcBt) << "restored" << loaded << "torrents from" << userText(torrentsDir(m_dataDir)) << "in" << clock.elapsed() << "ms ("
                 << recs.size() << "records read in" << readMs << "ms)";
    // [iss-9] the library seeds still to come: what their records say (the uploads of all sessions are in
    // m_seedUploads), so torrents() and what they uploaded are complete when init() returns
    for (const Record &rec : m_libQueue) {
        TorrentSnapshot sn;
        sn.id = rec.id;
        sn.name = !rec.name.isEmpty() ? rec.name : QFileInfo(rec.seededPath).fileName();
        sn.savePath = rec.savePath;
        sn.seededPath = rec.seededPath;
        sn.seededMtimeMs = rec.seededMtimeMs;   // [seedkeep-617]
        sn.added = rec.added;
        sn.uploadedBytes = m_seedUploads.value(rec.id);
        sn.i2pMode = rec.i2p;
        sn.ranOpenly = !rec.notRun;
        sn.seedPaused = rec.seedPaused;
        sn.state = TransferState::Queued;
        sn.statusText = transferStateText(sn.state);
        TorrentFile f;
        f.path = sn.name;
        sn.files << f;
        snaps.append(sn);
    }
    // hand the preliminary snapshots to the facade (it is blocked in init(); it will process them).
    // [iss-9] in one go: thousands of queued calls cost the main thread more than the work they carry
    struct Prelim {
        TorrentSnapshot snap;
        QByteArray hashes;
        std::shared_ptr<const lt::torrent_info> ti;
    };
    std::vector<Prelim> prelim;
    prelim.reserve(std::size_t(snaps.size()));
    for (const TorrentSnapshot &s : snaps) {
        const Torrent *t = find(s.id);
        const bool lib = t && librarySeed(*t);
        prelim.push_back({s, t && t->ti && !lib ? v1PieceHashes(*t->ti) : QByteArray(), lib ? t->ti : nullptr});
    }
    post([sink = m_sink, prelim = std::move(prelim), seedKeys] {
        if (!seedKeys.isEmpty())
            sink->wSeedKeys(seedKeys);   // [onepass-618]
        for (const Prelim &p : prelim) {
            sink->wTorrentAdded(p.snap, p.snap.seededPath);   // [iss-9] also of a library seed still to come
            if (p.snap.hasMetadata)
                sink->wTorrentMetadata(p.snap.id, p.hashes, p.snap, p.ti);
        }
    });
    if (m_libTotal > 0) {
        qCInfo(lcBt) << m_libTotal << "shared files seeded as torrents follow, at most" << kLibraryBatch << "at a time";
        m_libStartMs = m_clock.elapsed();
        scheduleLibraryBatch();
    }
    checkRowless();   // [seed-611] files deleted while the program was closed
    QMetaObject::invokeMethod(this, [this] { cleanRecords(); }, Qt::QueuedConnection);   // [seed-611] after init(), here
}

// [iss-9] the restore of one record (its resume data, its .torrent): false when it is not added (and why is logged)
bool Worker::restoreRecord(Record rec, bool haveRecord, QList<TorrentSnapshot> *snaps, const RecordFiles *files)
{
    lt::add_torrent_params atp;
    bool haveResume = false;
    const QString recordId = rec.id;   // the files were read under this name
    // [seed-611] a file that is there and cannot be opened or read is not a file that is gone: such a record is kept (unreadable)
    const QSet<QString> *names = m_recordsListed ? &m_recordNames : nullptr;
    ReadState resumeState = ReadState::Read, torrentState = ReadState::Absent;
    QByteArray fr = files ? files->resume : readWhole(resumeFile(m_dataDir, rec.id), &resumeState, names);
    // [readd-617] r8: the resume file is an earlier add's (Record::resumeForeign): never taken, the files are checked. It
    // goes when it can (the add's own replaces it anyway)
    if (rec.resumeForeign && haveRecord) {
        qCInfo(lcBt) << "torrent" << rec.id.left(8) << "the resume data there is of an earlier add: not used, the files are checked";
        fr.clear();
        resumeState = ReadState::Absent;
        removeFileChecked(resumeFile(m_dataDir, rec.id));
    }
    const bool unreadable = files ? files->unreadable : resumeState == ReadState::Unreadable;
    if (!fr.isEmpty()) {
        lt::error_code ec;
        atp = lt::read_resume_data(lt::span<char const>(fr.constData(), fr.size()), ec);
        haveResume = !ec;
        atp.upload_limit = atp.download_limit = -1;   // [seed-611] a stop's hold of the last run (pauseTellingTrackers())
        if (ec)
            qCWarning(lcBt) << "fastresume of" << rec.id << "rejected:" << qs(ec.message());
    }
    // [btaway-618] r7: data on record as its resume data says, before a full check asked for forgets it (a damaged record,
    // settleCutMove: a cut move's or a take's check): such a torrent whose folder is not there is held too (else its
    // folder was made again at that place)
    const bool dataOnRecord = haveResume && (atp.have_pieces.count() > 0 || !atp.unfinished_pieces.empty());
    const lt::typed_bitfield<lt::piece_index_t> claimedHave = haveResume ? atp.have_pieces : lt::typed_bitfield<lt::piece_index_t>();   // [btaway-618] round 8
    if (!haveRecord && (!haveResume || (atp.flags & lt::torrent_flags::seed_mode))) {
        if (unreadable) {   // [seed-611]
            qCWarning(lcBt) << "record" << rec.id << "cannot be read now: kept as it is, tried again at the next start";
            return false;
        }
        m_droppedSeeds.insert(rec.id);
        deletePersisted(rec.id);   // [lt-1] a library seed whose record a crash took: the library seeds it again
        return false;
    }
    // ==== [btaway-618] review item 5: a record that is there and is no record (BEGIN) ====
    // Empty, cut short or zeroed (a cut while it was written, a disk that had not written it): what it said is not known.
    // Restored from its resume data (its file names, priorities and folder are there) with a new record, and nothing of the
    // resume data taken on trust: checked in full at the add (checkInFullNow below), so a file a lying disk zeroed is not
    // seeded as whole. Its row in the engine decides the rest as for any torrent (a check first after a stop that was not
    // clean). (A library seed whose resume data is in seed mode is seeded again by the library: above. A torrent only
    // over I2P has its record on the hidden side: hiddenRecordExists before this)
    const bool recordDamaged = !haveRecord;
    if (recordDamaged)
        qCWarning(lcBt) << "record" << rec.id << "is damaged (no record in it): restored from its resume data, checked in full";
    // ==== [btaway-618] review item 5 (END) ====
    // the .torrent file: the metadata, and what belongs to it but not to its info part (trackers, web
    // seeds, piece layers). Resume data written before libtorrent 2.1 (an add that never got to its
    // first save) may not have them, they were part of the torrent_info then
    if (!atp.ti || (atp.trackers.empty() && atp.url_seeds.empty())) {
        const QByteArray tf = files ? files->torrent : readWhole(torrentFile(m_dataDir, rec.id), &torrentState, names);
        if (!tf.isEmpty()) {
            lt::error_code ec;
            lt::add_torrent_params fromFile = lt::load_torrent_buffer(lt::span<char const>(tf.constData(), tf.size()), ec, lt::load_torrent_limits{});
            if (!ec) {
                if (!haveResume) {
                    atp = std::move(fromFile);
                } else {
                    if (!atp.ti) atp.ti = fromFile.ti;
                    if (atp.trackers.empty()) {
                        atp.trackers = fromFile.trackers;
                        atp.tracker_tiers = fromFile.tracker_tiers;
                    }
                    if (atp.url_seeds.empty()) atp.url_seeds = fromFile.url_seeds;
                    if (atp.merkle_trees.empty()) {
                        atp.merkle_trees = fromFile.merkle_trees;
                        atp.merkle_tree_mask = fromFile.merkle_tree_mask;
                        atp.verified_leaf_hashes = fromFile.verified_leaf_hashes;
                    }
                }
            }
        }
    }
    if (!haveResume && !atp.ti && (unreadable || torrentState == ReadState::Unreadable)) {   // [seed-611]
        qCWarning(lcBt) << "cannot restore" << rec.id << "now: its resume data or .torrent cannot be read; kept as it is, tried again at the next start";
        return false;
    }
    if (!haveResume && !atp.ti) {
        if (rec.uri.startsWith(QLatin1String("magnet:"))) {
            lt::error_code ec;
            lt::parse_magnet_uri(rec.uri.toStdString(), atp, ec);
            if (ec) {
                qCWarning(lcBt) << "cannot restore" << rec.id << ":" << qs(ec.message());
                m_failedNow.insert(recordId);   // [seed-611] settleUnrestorable()
                return false;
            }
        } else {
            qCWarning(lcBt) << "cannot restore" << rec.id << ": no resume data, no metadata";
            if (!rec.seededPath.isEmpty()) {   // [lt-1] as above
                m_droppedSeeds.insert(rec.id);
                deletePersisted(rec.id);
            } else {
                m_failedNow.insert(recordId);   // [seed-611] settleUnrestorable()
            }
            return false;
        }
    }
    if (!haveResume) {
        atp.flags = (lt::torrent_flags::default_flags | lt::torrent_flags::auto_managed) & ~lt::torrent_flags::paused;
        if (!rec.seededPath.isEmpty())   // [lt-1] a crash took the resume data (see librarySeed())
            atp.flags |= lt::torrent_flags::seed_mode;
    }
    if (!rec.seededPath.isEmpty())   // [lt-1] a library file is never written to (seeds of earlier versions)
        atp.flags |= lt::torrent_flags::upload_mode;
    // [bt-defaults] a library seed runs outside libtorrent's queue (see runAgain()): also one that 6.00 added
    // auto-managed or that waited in the queue then. Paused and not auto-managed is a pause that stays (the
    // user's, or the file is no longer shared)
    if ((!rec.seededPath.isEmpty() || rec.noRow) && (!(atp.flags & lt::torrent_flags::paused) || (atp.flags & lt::torrent_flags::auto_managed)))   // [seed-611] noRow
        atp.flags &= ~(lt::torrent_flags::paused | lt::torrent_flags::auto_managed);
    if (atp.save_path.empty())
        atp.save_path = rec.savePath.toStdString();
    // reservations are never persisted: piece priorities are re-derived from file priorities
    atp.piece_priorities.clear();
    atp.flags &= ~lt::torrent_flags::duplicate_is_error;
    const QString id = hexId(atp.ti ? atp.ti->info_hashes() : atp.info_hashes);
    if (id != rec.id)
        qCWarning(lcBt) << "record" << rec.id << "holds torrent" << id;
    // [seed-611] a second record of a torrent (under another name than the torrent's): the one under its name is it
    if (m_t.count(id) || (recordId != id && QFileInfo::exists(recordFile(m_dataDir, id)))) {
        if (recordId != id)
            m_failedNow.insert(recordId);   // settleUnrestorable()
        return false;
    }
    rec.id = id;
    // [seed-611] a torrent without its row gives nothing before the library's list says that every file it covers is
    // shared (a file never in the list is not shared): held out of the session until then (rowlessHeld()), not ended
    if (rec.noRow && !m_haveSharing)
        rec.notShared = true;
    Torrent &t = m_t[id];
    t.id = id;
    t.rec = rec;
    t.claimedHave = claimedHave;   // [btaway-618] round 8
    // ---- [ghost-618] issue 73: what has no row fetches nothing, from its add on (one block: torrents WITHOUT a row) ----
    // - a torrent without its row (Record::noRow): upload only. libtorrent that finds a file of it missing or shorter (its
    //   resume data rejected, a full check) would fetch it again, into a file of the user's at its name if one is there
    //   now (when merged with btaway-618 round 5: such a file is judged by leftoverIsOwn as freeNamesForUnwanted does; a
    //   rowless torrent never writes, so it only decides whether checkRowless ends it). A torrent that is not a library
    //   seed and not rowless never starts in upload mode left by its rowless time (a note lost, its row back)
    // - a stream's torrent of an earlier run (the stream service removes it later): nothing until the engine names pieces
    //   players read. Before, that was set only at its add alert when the stream folder was known by then; at a start it
    //   was told after the networks' start, and the torrent fetched everything meanwhile. A row's torrent there (a stream
    //   kept as a download) is let go by the engine's reconcileTorrents
    if (rec.noRow)
        atp.flags |= lt::torrent_flags::upload_mode;
    else if (rec.seededPath.isEmpty())
        atp.flags &= ~lt::torrent_flags::upload_mode;
    //   r2: one fact decides, whether a row names it: a tell that names it lets it go (torrentsWithRows), and a torrent a
    //   tell names already (a session made in the middle of a run) is not restricted
    if (atp.ti && atp.ti->is_valid() && rec.seededPath.isEmpty() && inStreamCache(QString::fromStdString(atp.save_path))
        && !(m_rowsKnown && m_rowIds.contains(id))) {
        atp.piece_priorities.assign(std::size_t(atp.ti->num_pieces()), lt::dont_download);
        t.streamOn = t.streamRestrict = t.streamByCache = true;
    }
    // ---- [ghost-618] end ----
    bookDrop(id);   // [i77-618] known again once it is in the session
    // [eng-1] its resume data claims only pieces whose files were synced (it has the mark kSyncedKey): no sync of
    // every file at the next save (one fdatasync per file on the worker's thread at every start: thousands of
    // files held BitTorrent still for many seconds on a busy disk). A seed of a library file never syncs
    // (librarySeed()); resume data libtorrent rejects makes it sync everything again (fastresume_rejected_alert)
    if (haveResume && rec.seededPath.isEmpty() && resumeSyncedMark(fr)) {
        t.resumeTrusted = true;
        t.syncAll = false;
    }
    if (recordDamaged) {   // [btaway-618] review item 5: nothing of its resume data on trust; a record again
        checkInFullNow(t, atp);
        // its record may have said that it has no row (a finished torrent that seeds on without one): what the check finds
        // missing is not fetched by itself (the hold of a finished torrent, holdInParams); the engine's resume by its row
        // lifts it (resumeTorrent), as the user's Resume does
        holdInParams(t, atp);
        t.holdUntilRow = true;
        if (t.rec.savePath.isEmpty() && !atp.save_path.empty())
            t.rec.savePath = QDir::cleanPath(QString::fromStdString(atp.save_path));
        persistRecord(t);
    }
    // [frag-611] a drop of files noted: it was in effect when its resume data has its mark, or when it was released as it
    // was ("check"). Else the edited resume data never reached the disk and nothing changed: the note and the sidecar go
    if (!t.rec.drop.isEmpty() && !t.rec.drop.value(QStringLiteral("check")).toBool()
        && (!haveResume || dropMarkOf(fr) != t.rec.drop.value(QStringLiteral("mark")).toString())) {
        qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "a drop of files that had not begun: forgotten";
        t.rec.drop.clear();
        QFile::remove(sidecarFile(id));
        persistRecord(t);
    } else if (!t.rec.drop.isEmpty() && !t.rec.drop.value(QStringLiteral("check")).toBool() && atp.ti) {
        // [frag-611] taken up (swapRecover): the files that go are set aside while libtorrent comes (as in swapRemoved).
        // A file already under its hidden name (a stop came while it was aside) IS the torrent's: it stays the drop's
        // (review D1); when another file is under its name now, that name is taken: the file is decided where it is
        // (TorrentFileContent::at) and nothing is written back into that name. Its folder not there (a drive away): its
        // entry stays until it is back (review D2). A write by somebody else under the hidden name is found when it is
        // put back (swapPutBack, D5)
        const lt::file_storage &fs = atp.ti->layout();
        const std::string save = atp.save_path.empty() ? rec.savePath.toStdString() : atp.save_path;
        const QString mark = t.rec.drop.value(QStringLiteral("mark")).toString();
        QVariantMap aside = t.rec.drop.value(QStringLiteral("aside")).toMap();
        QVariantList taken = t.rec.drop.value(QStringLiteral("taken")).toList();
        QStringList toMove;
        for (const QVariant &v : t.rec.drop.value(QStringLiteral("files")).toList()) {
            const int i = v.toInt();
            if (i < 0 || i >= fs.num_files()) continue;
            const QString path = QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(i), save));
            const QString hidden = asideName(path, mark);
            if (QFileInfo(hidden).isFile()) {
                if (QFileInfo::exists(path) && !taken.contains(i)) {
                    // [btaway-618] the torrent's file takes a free name beside it before the add: libtorrent writes into
                    // a file it finds under the name of an unwanted file (its share of a piece fetched for a neighbour),
                    // and that name holds the user's file now. The file set aside stays decided where it is (taken: a
                    // whole one gets that free name at the end, swapFilesDone; an incomplete one keeps its hidden name)
                    const QFileInfo named(path);
                    const QString to = QDir(named.absolutePath()).filePath(mx::names::freeName(named.absolutePath(), named.fileName(),
                                                                                                otherNamesIn(fs, t.rec.names, i, named.absolutePath(), save)));
                    t.rec.names.insert(i, QDir(QString::fromStdString(save)).relativeFilePath(to));
                    qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "file" << i
                                              << "of a drop is under its hidden name and another file is under its name now: the torrent's file is"
                                              << userText(QFileInfo(to).fileName()) << "now, nothing is written into the other file";
                    // [btfix11-618] spelled as swapPutBack() looks it up (Windows: "\\"; with "/" the engine was not told where it is)
                    aside.insert(QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(i), save)), hidden);
                    taken << i;
                    continue;
                }
                aside.insert(path, hidden);
                continue;
            }
            if (!QFileInfo(path).isFile()) continue;   // gone, or its folder is away (its entry stays)
            aside.insert(path, hidden);
            toMove << path;
        }
        t.rec.drop.insert(QStringLiteral("aside"), aside);
        if (!taken.isEmpty()) t.rec.drop.insert(QStringLiteral("taken"), taken);
        persistRecord(t);
        for (const QString &path : std::as_const(toMove)) {
            const QString hidden = asideName(path, mark);
            const mx::FileIdentity before = mx::fileIdentityOf(path);
            if (QFileInfo::exists(hidden) || !QFile::rename(path, hidden)) {
                qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "a file of a drop cannot be set aside: a check of the whole torrent follows the delete";
                t.rec.drop.insert(QStringLiteral("check"), true);
                aside.remove(path);
                t.rec.drop.insert(QStringLiteral("aside"), aside);
                persistRecord(t);
                continue;
            }
            noteRenamedOrigin(t, atp.ti, save, path, hidden, before);   // OctoMX's own rename: its change time again
        }
        persistRecord(t);
    }
    t.torrentFileWritten = files && id == recordId ? files->torrentExists : QFileInfo::exists(torrentFile(m_dataDir, id));
    if (atp.ti == nullptr || !atp.ti->priv()) {
        for (const QString &u : m_userTrackers)
            if (std::find(atp.trackers.begin(), atp.trackers.end(), u.toStdString()) == atp.trackers.end())
                atp.trackers.push_back(u.toStdString());
    }
    applyTrackerEdit(atp, rec.trackers);   // [trk-1]
    atp.max_connections = m_cfg.maxConnectionsPerTorrent;
    atp.max_uploads = m_cfg.maxUploadsPerTorrent;
    if (!m_cfg.pex)
        atp.flags |= lt::torrent_flags::disable_pex;
    stripWebSeeds(atp, m_cfg.webSeeds);   // [net-3] off: libtorrent must never see them
    // torrent::init() calls we_have() → piece_finished_alert for every piece in the resume
    // data; those are not new verifications, so they are not reported again
    t.replayed.assign(atp.have_pieces.size(), false);
    for (std::size_t i = 0; i < t.replayed.size(); ++i)
        t.replayed[i] = atp.have_pieces[lt::piece_index_t(int(i))];
    t.restoredHave = t.replayed;
    if (librarySeed(t))   // [lt-1]
        atp.total_uploaded = qMax<std::int64_t>(atp.total_uploaded, m_seedUploads.value(id));
    t.uploadedAtStart = atp.total_uploaded;   // [ui-l]
    // [seedkeep-617] a library seed whose file is not there at this start (a drive not mounted yet): held like one whose
    // folder is offline until its file is listed and there (applySharing()). Added now, libtorrent would reject its
    // resume data and the file would be taken as changed (its torrent removed) before the library has said it is away
    if (!rec.seededPath.isEmpty() && !rec.notShared && !QFileInfo::exists(rec.seededPath))
        t.rec.notShared = rec.notShared = true;
    if (rec.seedPaused   // [iss-5] the user paused its seeding: also when the resume data was lost or older
        || (rec.notShared && (!rec.seededPath.isEmpty() || rec.noRow)))   // [iss-47] B6 a library seed whose folder is offline; [seed-611]
        atp.flags = (atp.flags | lt::torrent_flags::paused) & ~lt::torrent_flags::auto_managed;
    prepareI2p(atp, m_cfg, rec);
    applyNamesAt(t, atp);   // [iss-12] each file under the name it is found under
    if (rec.seededPath.isEmpty())
        restoreNamesState(t, atp);   // [iss-12]
    // ==== [btaway-618] review r6: a take a stop cut before its judge answered (BEGIN, 1 of 2) ====
    // [btaway-618] 6.18 (mx::kTorrentTakeOff): no take of a torrent in this version: a record with the mark can only come
    // from a development build, and is a take that never happened. Its record already names the folder taken (savePath);
    // the folder before the take is the one its data was noted in (dataDriveOf: a take never changes it, only the judge's
    // answer does). The torrent goes back to that folder (savePath; the drive note and fullCheck stay as they are), the mark
    // is cleared, the record written, nothing is judged: the ordinary path for that folder (held while it is not there or
    // not on its drive). Round 8 (the review of round 7): nothing is ever added at the folder taken, where a file of the
    // user's at one of its names would have been written into. A record without that folder: held for good in the folder
    // it names (holdForGood; the mark stays, so every start does the same) until the user removes it
    if (t.rec.takePending && mx::kTorrentTakeOff) {
        const QString taken = QDir::cleanPath(atp.save_path.empty() ? t.rec.savePath : QString::fromStdString(atp.save_path));
        if (!t.rec.dataDriveOf.isEmpty()) {
            const QString before = QDir::cleanPath(t.rec.dataDriveOf);
            atp.save_path = before.toStdString();
            t.rec.savePath = before;
            t.rec.takePending = false;
            persistRecord(t);
            qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "has the mark of a take of its files (not in this version): ignored, nothing is judged;"
                                      << "it is in its folder of before the take again:" << userText(QDir::toNativeSeparators(before))
                                      << (before == taken ? "(the same folder)" : "(not the folder taken)");
        } else {
            t.holdForGood = true;
            qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "has the mark of a take of its files (not in this version) and its record does not hold"
                                      << "the folder of before the take: it waits in" << userText(QDir::toNativeSeparators(taken))
                                      << "and is never added by itself (remove it)";
        }
    } else if (t.rec.takePending) {   // the blocks of pieces not whole as its resume data lists them, for the judge
        t.taking = true;              // (settleCutMove's full check forgets them)
        t.takeUnfinished = atp.unfinished_pieces;
    }
    // ==== [btaway-618] review r6 (END, 1 of 2) ====
    settleCutMove(t, atp);   // [del-611] before its snapshot: the folder it is in
    // [btaway-618] a download with data on record whose folder is not there now (a drive not mounted, a share that does
    // not answer), or is on another drive than the one its data was written on and holds none of its files (the mount
    // point of a drive not mounted, a folder made again there, another stick at the same letter): libtorrent would reject
    // its resume data, find nothing, make the folder again at that place and download everything again into it. It is
    // held out of the session (nothing is made there, its record stays as it is) until the folder is back on its drive
    // (lookHeldFolders()). A download with nothing on record and no drive noted (round 6: the drive is noted also at 0 %,
    // noteDataDrive) is added: its folder is made as before. The folder is looked at once for all the downloads in it
    // (heldFolderNow)
    if (rec.seededPath.isEmpty() && !rec.noRow && !t.leavingOnly && !(t.rec.afterRename & Record::kAfterRemove) && !t.cut
        && ((haveResume && (dataOnRecord || atp.have_pieces.count() > 0 || !atp.unfinished_pieces.empty()))
            // [btaway-618] round 6: a drive noted for its folder holds it also with nothing on record (0 %, its resume data
            // lost): libtorrent would make the folder on its first write, in the mount point of a drive not there
            || (!t.rec.dataDrive.isEmpty() && t.rec.dataDriveOf == QDir::cleanPath(QString::fromStdString(atp.save_path))))
        && !atp.save_path.empty()) {
        const QString save = QDir::cleanPath(QString::fromStdString(atp.save_path));
        const QString noted = t.rec.dataDriveOf == save ? t.rec.dataDrive : QString();
        const bool zero = nothingOnRecord(t, atp);   // [btaway-618] round 8
        const HeldFolder now = heldFolderNow(save, noted, zero ? wantedFiles(atp) : claimedFiles(atp, 16, &t.claimedHave), zero,
                                             zero ? allWanted(atp) : std::function<QStringList()>());
        if (!now.release) {
            t.folderWait = save;
            if (now.prove)   // [btaway-618] round 8: its files there, on a drive not proven its own: their pieces are read first
                queueProof(t, now.root);
            if (now.there)
                qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "its folder" << userText(QDir::toNativeSeparators(save))
                                          << "is on another drive than its data (files there:" << now.filesThere
                                          << "): it waits for its drive, or for Change Destination";
        } else if ((now.filesThere || (zero && !noted.isEmpty())) && !now.root.isEmpty() && (t.rec.dataDriveOf != save || t.rec.dataDrive != now.root)
                   && !t.rec.takePending) {   // [btaway-618] review r6: a take not judged: its drive is noted by the judge's answer
            if (!noted.isEmpty() && !zero)   // its files are on another drive than its data was written on
                checkInFullOnOtherDrive(t, atp, noted, now.root);
            t.rec.dataDrive = now.root;   // a record of 6.17, one moved, or a drive mounted over the noted place
            t.rec.dataDriveOf = save;
            persistRecord(t);
        }
    }
    if (t.holdForGood && !atp.save_path.empty())   // [btaway-618] round 8 (see above)
        t.folderWait = QDir::cleanPath(QString::fromStdString(atp.save_path));
    // ==== [btaway-618] review r6: a take a stop cut before its judge answered (BEGIN, 2 of 2) ====
    // Held in the folder it was taken in, whatever is there: the look at held folders finds that folder and starts the judge
    // again (takeHeldAt); only the judge's answer adds it (releaseTorrent refuses a take otherwise)
    if (t.taking && !t.leavingOnly && !(t.rec.afterRename & Record::kAfterRemove) && !atp.save_path.empty()) {
        t.folderWait = QDir::cleanPath(QString::fromStdString(atp.save_path));
        qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "was taken in" << userText(QDir::toNativeSeparators(t.folderWait))
                                  << "and a stop came before its files there were judged: it waits, they are judged again";
    } else if (t.taking && (t.leavingOnly || (t.rec.afterRename & Record::kAfterRemove))) {
        t.taking = false;   // it only leaves (without deleting anything there: removeTorrent())
    }
    // ==== [btaway-618] review r6 (END, 2 of 2) ====
    // ==== [btaway-618] round 6: a finished torrent with a row (BEGIN) ====
    // It never fetches by itself: added upload-only (no block is requested, it uploads what it has) until the check at
    // its add finds it whole (uploadHoldChecked). Found not whole (a file deleted, shorter, changed, on a drive that came
    // back, in a folder taken by Change Destination): it stays so and says why; only the user's Resume fetches the rest
    // (setSeedingPaused). A record before 6.18: finished when its resume data has every piece of the files wanted
    if (!t.rec.completeKnown && haveResume && wholeInParams(atp)) {
        t.rec.complete = t.rec.completeKnown = true;
        persistRecord(t);
    }
    if (finishedWithRow(t.rec) && !t.leavingOnly && !(t.rec.afterRename & Record::kAfterRemove)) {
        holdInParams(t, atp);
        bool fileGone = false;
        if (haveResume && t.folderWait.isEmpty() && !t.holdForGood)   // (after the held block: only a folder it is added in)
            fileGone = judgeChangedAtStart(t, atp);
        // [btaway-618] third merge: libtorrent checks a paused torrent only once it runs. One whose seeding the user paused
        // and that is checked in full now (judgeChangedAtStart) runs for its check, upload only (the hold above: nothing is
        // fetched or written), and is paused again when the check ends (pauseAfterCheck, as Verify File does); else it
        // stood "checking" for good and its finished state and the user's pause were never seen
        if (t.fullCheckRunning && t.rec.seedPaused && !t.rec.notShared && t.uploadHold && (atp.flags & lt::torrent_flags::paused)
            && !(atp.flags & lt::torrent_flags::auto_managed)) {
            atp.flags &= ~lt::torrent_flags::paused;
            t.pauseAfterCheck = true;
        }
        // [btfix11-618] so for one that was queued and is checked in full now (libtorrent rejects its resume data when a file is
        // gone): the hold took the flag by which the queue checked it. Upload only; found whole, the end of the hold gives it
        // back to the queue. A healthy one is not checked and waits as it was
        if ((t.fullCheckRunning || fileGone) && t.holdAuto && !t.rec.notShared && !t.rec.seedLimitReached && (atp.flags & lt::torrent_flags::paused)) {
            atp.flags &= ~lt::torrent_flags::paused;
            qCInfo(lcBt) << "torrent" << id.left(8) << "was queued: it runs upload only for the check of its files";
        }
    }
    // ==== [btaway-618] round 6: a finished torrent with a row (END) ====
    if (t.rec.afterRename & Record::kAfterRemove) {
        // [readd-617] r4: its removal was asked before the stop and waited for a step (a rename, a drop): it ends the step
        // and leaves (pendingOps), told to nobody: the facade never has this add (kLeavingAtStart), an add of the id
        // meanwhile waits for it as at run time (addTorrent)
        t.gen = kLeavingAtStart;
        quietToLeave(t, &atp);   // [readd-617] r5 (F4): never announced, nobody connects
        qCInfo(lcBt) << "torrent" << id.left(8) << "was being removed at the stop: it ends what it was doing and leaves";
    } else {
        TorrentSnapshot first = snapshotFromParams(atp, t.rec);
        first.folderWaiting = t.folderWait;   // [btaway-618]
        first.takePending = t.taking;          // [btaway-618] review r6
        heldFlags(t, first);                   // [btaway-618] round 8
        if (!t.folderWait.isEmpty() && t.rec.dataDriveOf == t.folderWait)
            first.folderDrive = t.rec.dataDrive;
        putCut(t, first);   // [net-611] what the engine is to do about a cut move, at once with the row
        snaps->append(first);
        // [readd-617] r5: the note of left names of an add of the id that left before (rebaseNames) was used by this add
        // (a stop came before it went) or is of no use: this add has its own names
        if (const QString ln = leftNamesFile(id); !m_recordsListed || m_recordNames.contains(QFileInfo(ln).fileName()))
            QFile::remove(ln);
    }
    // [btfix11-618] it was stopped before the restart (paused as saved; a hold and a guard save what it was before them): the
    // mark again. Not while a rename a stop cut (Record::heldRun) or its names still to be decided hold the state, nor one that
    // was queued (paused and auto-managed: the upload-only hold above took that flag, holdAuto keeps it), but for one over
    // its seed limit (noted before the resume data says so)
    if ((atp.flags & lt::torrent_flags::paused) && !(atp.flags & lt::torrent_flags::auto_managed) && !t.rec.notShared && !t.rec.seedPaused
        && (!t.holdAuto || t.rec.seedLimitReached) && !t.rec.heldRun && t.rec.namesDecided && t.rec.seededPath.isEmpty())
        t.stoppedFor = t.rec.seedLimitReached ? Torrent::Stopped::SeedLimit : Torrent::Stopped::Paused;
    if (atp.ti)
        t.ti = atp.ti;
    checkOriginsAtStart(t, atp.save_path);   // [frag-611] before libtorrent can write
    // [btaway-618] r8: a restored quiet seed (a shared file seeded as a torrent, one without its row) is not announced on
    // the LAN nor by libtorrent on the DHT from its add on, as a new one (BtPlugin::onSeedHashed): the add_torrent_alert's
    // set_flags came after libtorrent's announce queue had reached it when the worker was slow (one LAN announce seen)
    if (quietSeed(t))
        atp.flags |= lt::torrent_flags::disable_lsd | lt::torrent_flags::disable_dht;
    if (!t.rec.drop.isEmpty() && !t.rec.drop.value(QStringLiteral("check")).toBool() && t.rec.namesDecided)
        swapHoldInParams(atp, t.rec.drop.value(QStringLiteral("touch")));   // [frag-611] a drop taken up: held from the add on
    if (t.leavingOnly) {   // [readd-617] r5 (F6): one that only leaves never waits to start (its removal and an add since wait for it)
        sessionAdd(t, std::move(atp), false);
    } else if (const qint64 wait = rec.startAfter - QDateTime::currentMSecsSinceEpoch(); wait > 0) {   // [i2p-1] see releaseTorrent()
        if (!t.folderWait.isEmpty())   // [btaway-618] the timer's release waits for the folder too (releaseTorrent())
            qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "its folder is not there:" << userText(QDir::toNativeSeparators(t.folderWait))
                                      << "; it waits for it, nothing is made there";
        t.later = std::make_shared<lt::add_torrent_params>(std::move(atp));
        QTimer::singleShot(int(qMin<qint64>(wait, 24 * 3600000LL)), this, [this, id] { releaseTorrent(id); });
    } else if (!t.folderWait.isEmpty()) {   // [btaway-618] see above
        t.later = std::make_shared<lt::add_torrent_params>(std::move(atp));
        qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "its folder is not there:" << userText(QDir::toNativeSeparators(t.folderWait))
                        << "; it waits for it, nothing is made there";
    } else if (t.taking && !(t.rec.afterRename & Record::kAfterRemove)) {
        // [btaway-618] review r6: the invariant of releaseTorrent() at the start: a take is added only with its judge's
        // answer. Never reached by design (it is held in its folder above); if it is, it is refused, not added
        t.later = std::make_shared<lt::add_torrent_params>(std::move(atp));
        qCWarning(lcBt) << "torrent" << id.left(8) << "is not added at this start: the files in the folder it was taken in are not judged yet";
    } else if (rec.notShared && (!rec.seededPath.isEmpty() || rec.noRow)) {   // [seed-611] noRow: its files are not shared
        // [iss-47] B6 a library seed whose folder was offline: libtorrent would find its file missing, forget its
        // pieces and read the whole file again when it is back. It is added when the file is in the list again
        // (applySharing())
        t.later = std::make_shared<lt::add_torrent_params>(std::move(atp));
        if (rec.noRow)
            qCInfo(lcBt) << "torrent" << id << "without its row waits until its files are shared";
        else
            qCInfo(lcBt) << "library seed" << id << "waits for its folder";
    } else {
        sessionAdd(t, std::move(atp));   // [probe-604]
    }
    return true;
}

void Worker::scheduleLibraryBatch()
{
    if (m_libBatchPosted)
        return;
    m_libBatchPosted = true;
    // [probe-604] test seam (tests/bt/tst_bt_parent.cpp): each batch that much later, so a test can ask for a file list
    // before a library seed of the same torrent comes
    const int seamMs = qEnvironmentVariableIntValue("MX_TEST_LIBRARY_BATCH_DELAY_MS");
    if (seamMs > 0) {
        QTimer::singleShot(seamMs, this, [this] { restoreLibraryBatch(); });
        return;
    }
    QMetaObject::invokeMethod(this, [this] { restoreLibraryBatch(); }, Qt::QueuedConnection);
}

void Worker::sessionAdd(Torrent &t, lt::add_torrent_params atp, bool openly)
{
    if (m_probes.count(t.id)) {
        t.later = std::make_shared<lt::add_torrent_params>(std::move(atp));
        t.behindProbe = true;
        qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "waits for the fetch of its file list to leave the session";
        stopProbe(t.id);
        return;
    }
    if (openly)
        noteRunsOpenly(t, &atp);
    // [btaway-618] a wish given while it was out of the session (Select Files while it waited for its folder) is what the
    // add wants: a file unticked meanwhile is not wanted for a moment (libtorrent would write into a file at its name);
    // a file ticked meanwhile is looked at as the unwanted ones are (it was not wanted when that file came)
    std::vector<lt::download_priority_t> before;
    if (!t.pendingWanted.isEmpty() && t.rec.namesDecided && t.rec.seededPath.isEmpty() && atp.ti && atp.ti->is_valid()) {
        const std::vector<lt::download_priority_t> want = wantedPriorities(t);
        if (!want.empty()) {
            before = atp.file_priorities;
            before.resize(want.size(), (atp.flags & lt::torrent_flags::default_dont_download) ? lt::dont_download : lt::default_priority);
            atp.file_priorities = want;
        }
    }
    freeNamesForUnwanted(t, atp, before);   // [btaway-618] before libtorrent can write
    // [btfix11-618] nor is one added running (after a drop, a rename a stop cut, a wait) that a stop stopped. For its check it may
    if ((!(atp.flags & lt::torrent_flags::paused) || (atp.flags & lt::torrent_flags::auto_managed)) && !t.pauseAfterCheck
        && refuseRun(t, "its add", Ask::Add))
        atp.flags = (atp.flags | lt::torrent_flags::paused) & ~lt::torrent_flags::auto_managed;
    guardAtAdd(t, atp);   // [ghost-618] no rows tell names it yet: upload only until one does
    m_ses->async_add_torrent(std::move(atp));
}

namespace {
// [btaway-618] round 5: at most this many bytes are read to tell whose a file is (once per file: Record::leftOwn); a
// larger one that is not all holes is not told in time and counts as somebody else's
constexpr qint64 kLeftoverReadLimit = qint64(1) << 30;

bool onlyZeros(const QByteArray &b)
{
    static const QByteArray none(64 * 1024, '\0');
    for (qint64 at = 0; at < b.size(); at += none.size()) {
        const qint64 n = qMin<qint64>(none.size(), b.size() - at);
        if (memcmp(b.constData() + at, none.constData(), size_t(n)) != 0)
            return false;
    }
    return true;
}
// [btaway-618] review r6 re-check: where a slice starts in its piece
qint64 sliceStart(const std::vector<lt::file_slice> &slices, const lt::file_slice &one)
{
    qint64 off = 0;
    for (const lt::file_slice &sl : slices) {
        if (&sl == &one)
            return off;
        off += sl.size;
    }
    return -1;
}

// [btaway-618] review r6 re-check: the bytes of piece p from inPiece on, len long, from libtorrent's part file (the shares
// of files that were not wanted: a slot of a piece size per piece, see Worker::padPartFile); empty when it has none
QByteArray partFileBytes(const QString &partFile, const lt::torrent_info &ti, lt::piece_index_t p, qint64 inPiece, qint64 len)
{
    QFile f(partFile);
    if (inPiece < 0 || !f.open(QIODevice::ReadOnly))
        return QByteArray();
    const qint64 pieces = ti.num_pieces(), size = ti.piece_length();
    const qint64 header = ((2 + pieces) * 4 + 1023) & ~qint64(1023);
    const QByteArray h = f.read(header);
    if (h.size() < header || qFromBigEndian<quint32>(h.constData()) != quint32(pieces) || qFromBigEndian<quint32>(h.constData() + 4) != quint32(size))
        return QByteArray();
    const qint32 slot = qFromBigEndian<qint32>(h.constData() + 8 + 4 * static_cast<int>(p));
    if (slot < 0 || slot >= pieces || !f.seek(header + qint64(slot) * size + inPiece))
        return QByteArray();
    return f.read(len);
}
} // namespace

// [btaway-618] round 5: is the file at the name of the torrent's file i the torrent's own, as an earlier run left it (a
// share of a piece fetched for a wanted neighbour, written into a file that was there; a file that libtorrent made when
// it was ticked and could not fill: 6.11's "file too short"; a file once wanted, then unticked), told by its content
// alone. Review r6 of round 6 (and its re-check: a positive proof): a file is the torrent's only when
//   (P) at least one piece that covers bytes of THIS file hashes right (with the bytes of the other files of that piece
//       where they are now: on the disk, or in libtorrent's part file `partFile` for a file that is not on the disk), AND
//   (E) every other byte of it is accounted for: (a) its share of a piece that hashes right, or (b) in a piece that
//       does not: zeros (never written), or (a take only: checkedAfter, and a file that was wanted, whose blocks went
//       into the file itself and not into the part file) bytes in blocks that the torrent's last resume data lists as
//       written for that unfinished piece (`unfinished`: a bitmask of blocks per piece; empty: only zeros count)
// and it is no longer than the torrent's file. Without (P) it is somebody else's whatever (E) says: a file of zeros
// (another program's preallocated file), the user's short file inside listed blocks. Anything else is somebody else's
// too: one non-zero byte nothing explains, longer, a link, a read that fails, a v2-only torrent, more than `readLimit` to
// read. Somebody else's file keeps its name and is never written into or deleted (it is never noted in Record::leftOwn);
// the torrent's file takes a free name. The cost: a damaged copy of the torrent's own file, blocks written after the last
// resume data before a crash, the torrent's own file before its first piece (zeros) and its own small file whose
// covering piece cannot be proven (a neighbour missing) are fetched again under a free name, the old file stays; nothing
// of anyone's is lost.
// checkedAfter false (round 5: an unwanted file kept as it is, no check after): a piece the torrent has (`have`) must
// hash right (libtorrent takes an unwanted file that is on the disk for that file's data, not its part file, and would
// read zeros for a piece it has). checkedAfter true (round 6: the files at a place they are taken from, Change
// Destination on a held row, checked in full there): what the torrent has does not matter, the check after finds it.
// Round 5 never uses listed blocks (rule (b) is the take's alone). *unexplained: the number of pieces with bytes that
// nothing explains
static bool leftoverIsOwn(const lt::torrent_info &ti, const lt::typed_bitfield<lt::piece_index_t> &have,
                          const std::map<lt::piece_index_t, lt::bitfield> &unfinished, int i, const QString &path,
                          const std::function<QString(int)> &pathOf, QString *why, bool checkedAfter = false,
                          qint64 readLimit = kLeftoverReadLimit, int *unexplained = nullptr, const QString &partFile = QString(),
                          const QSet<int> *wanted = nullptr, int *edgesExcused = nullptr)
{
    bool proved = false;   // (P) a piece with bytes of this file hashes right
    // [btaway-618] review r6 re-check (the edge rule, a take only): its shares of edge pieces whose other part is a file
    // that is not there or not wanted cannot be judged; they are left to the check after when every piece wholly inside
    // it hashes right and there is one at least
    int edgesUnjudged = 0, innerRight = 0, innerOther = 0;
    int foreign = 0;   // pieces with bytes nothing explains
    if (unexplained)
        *unexplained = 0;
    const lt::file_storage &fs = ti.layout();
    const lt::file_index_t fi(i);
    const QFileInfo info(path);
    if (info.isSymLink() || !info.isFile()) {
        *why = QStringLiteral("a link or not a plain file");
        return false;
    }
    const qint64 size = fs.file_size(fi), len = info.size();
    if (len > size) {
        *why = QStringLiteral("longer than the torrent's file");
        return false;
    }
    if (size <= 0)
        return true;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        *why = QStringLiteral("cannot be read");
        return false;
    }
    qint64 budget = readLimit;
    int firstForeign = -1;
    const lt::piece_index_t first = fs.map_file(fi, 0, 1).piece, last = fs.map_file(fi, size - 1, 1).piece;
    for (lt::piece_index_t p = first; p <= last; ++p) {
        const int psize = fs.piece_size(p);
        const std::vector<lt::file_slice> slices = fs.map_block(p, 0, psize);
        qint64 at = -1, n = 0, inPiece = 0;   // the file's share of the piece: where in the file, how long, where in the piece
        {
            qint64 off = 0;
            for (const lt::file_slice &sl : slices) {
                if (static_cast<int>(sl.file_index) == i) {
                    at = sl.offset;
                    n = sl.size;
                    inPiece = off;
                }
                off += sl.size;
            }
        }
        const bool had = !checkedAfter && static_cast<int>(p) < have.size() && have.get_bit(p);
        if (at < 0 || n <= 0 || (at >= len && !had))
            continue;
        const qint64 there = qBound<qint64>(0, len - at, n);
        budget -= there;
        if (budget < 0) {
            *why = QStringLiteral("too large to be read now");
            return false;
        }
        QByteArray mine;
        if (there > 0 && f.seek(at))
            mine = f.read(there);
        if (mine.size() != there) {
            *why = QStringLiteral("cannot be read");
            return false;
        }
        if (!had && onlyZeros(mine))
            continue;   // (b) never written
        bool right = false;
        bool inner = true, neighbourAway = false;   // wholly inside this file; another file of the piece not there or not wanted
        for (const lt::file_slice &sl : slices) {
            if (static_cast<int>(sl.file_index) == i || sl.size <= 0)
                continue;
            inner = false;
            if (fs.pad_file_at(sl.file_index))
                continue;
            const QString other = pathOf(static_cast<int>(sl.file_index));
            const QFileInfo oi(other);
            if ((wanted && !wanted->contains(static_cast<int>(sl.file_index))) || !oi.isFile() || oi.isSymLink())
                neighbourAway = true;   // (a FIFO, a device, a link at its name: not the torrent's file there)
            // ([btfix11-618] a neighbour there at another size is no excuse: a piece of the two that is wrong counts against
            // this file, so an edit at its edge beside a resized neighbour is never taken for the torrent's bytes)
        }
        if (ti.info_hashes().has_v1()) {   // (a) the piece hashes right (bytes past the file's end count as zeros)
            const QByteArray padded = mine + QByteArray(int(n - there), '\0');
            lt::hasher h;
            bool whole = true;
            for (const lt::file_slice &sl : slices) {
                QByteArray b;
                if (static_cast<int>(sl.file_index) == i) {
                    b = padded;
                } else if (fs.pad_file_at(sl.file_index)) {
                    b = QByteArray(int(sl.size), '\0');
                } else {
                    const QString other = pathOf(static_cast<int>(sl.file_index));
                    budget -= sl.size;
                    // [btaway-618] review r6 re-check: the share of a file that was not wanted is in the part file (what is
                    // at its name may be anybody's); of one not on the disk too, if the part file has it
                    const bool unwantedOther = wanted && !wanted->contains(static_cast<int>(sl.file_index));
                    if (!partFile.isEmpty() && (unwantedOther || (!QFileInfo::exists(other) && !QFileInfo(other).isSymLink())))
                        b = partFileBytes(partFile, ti, p, sliceStart(slices, sl), sl.size);
                    // only a plain file is opened (a FIFO or a device would hold the judge for ever; a link: not the torrent's)
                    const QFileInfo otherInfo(other);
                    if (b.size() != sl.size && !unwantedOther && otherInfo.isFile() && !otherInfo.isSymLink()) {
                        QFile o(other);
                        if (o.open(QIODevice::ReadOnly) && o.seek(sl.offset))
                            b = o.read(sl.size);
                    }
                }
                if (b.size() != sl.size || budget < 0) {
                    whole = false;
                    break;
                }
                h.update(lt::span<char const>(b.constData(), b.size()));
            }
            right = whole && h.final() == ti.hash_for_piece(p);
        }
        if (right) {
            proved = proved || there > 0;
            innerRight += inner ? 1 : 0;
            continue;
        }
        innerOther += inner ? 1 : 0;
        // (b) the blocks the torrent wrote of this piece, as its last resume data lists them: every byte outside them zero
        bool explained = false;
        if (!had && checkedAfter) {   // [btaway-618] review r6 re-check: never in round 5
            const auto u = unfinished.find(p);
            if (u != unfinished.end()) {
                explained = true;
                constexpr qint64 kBlock = lt::default_block_size;
                for (qint64 k = inPiece / kBlock; explained && k * kBlock < inPiece + there; ++k) {
                    if (k < u->second.size() && u->second.get_bit(int(k)))
                        continue;   // written by the torrent
                    const qint64 from = qMax<qint64>(k * kBlock, inPiece) - inPiece, to = qMin<qint64>((k + 1) * kBlock, inPiece + there) - inPiece;
                    explained = onlyZeros(QByteArray::fromRawData(mine.constData() + from, to - from));
                }
            }
        }
        if (explained)
            continue;
        if (checkedAfter && !inner && neighbourAway && ti.info_hashes().has_v1()) {   // the edge rule (see above)
            ++edgesUnjudged;
            continue;
        }
        if (!ti.info_hashes().has_v1() && !had) {
            *why = QStringLiteral("bytes in it and no piece hashes to check them with (a v2 torrent)");
            return false;
        }
        if (firstForeign < 0)
            firstForeign = static_cast<int>(p);
        ++foreign;
        if (!checkedAfter)   // round 5: the first one decides (nothing more to tell)
            break;
    }
    if (unexplained)
        *unexplained = foreign;
    if (edgesExcused)
        *edgesExcused = edgesUnjudged;
    if (foreign > 0)
        *why = QStringLiteral("%1 pieces of it hold bytes the torrent cannot account for, the first piece %2 (not its pieces, not zeros, not blocks its "
                              "resume data lists as written)").arg(foreign).arg(firstForeign);
    else if (!proved)   // [btaway-618] review r6 re-check: (P)
        *why = QStringLiteral("no piece with bytes of it hashes right: nothing proves it the torrent's (zeros, or bytes nothing can check)");
    else if (edgesUnjudged > 0 && (innerRight == 0 || innerOther > 0))
        *why = QStringLiteral("its edge pieces cannot be checked (a file beside it is not there) and not every piece wholly inside it hashes right");
    return foreign == 0 && proved && (edgesUnjudged == 0 || (innerRight > 0 && innerOther == 0));
}

// [btaway-618] libtorrent writes into a file it finds at the name of an unwanted file when the torrent is added (its share
// of a piece fetched for a wanted neighbour; mmap_storage initialize). A file there that this torrent did not make (the
// user's, another program's) is never written into: the torrent's file takes a free name beside it ("b (2).bin") before
// the add, and is downloaded under that name if it is wanted later. Ours is a file whose origin the record notes
// (libtorrent made it: Record::origins) and that is still that file (mx::FileIdentity: volume, inode or file id, birth
// time), or (round 5) one without that note (a record before 6.11, a file system without birth times, a file libtorrent
// made and never wrote) whose content proves it the torrent's (leftoverIsOwn; the answer is kept: Record::leftOwn).
// Anything else counts as somebody else's. Only an unwanted file that shares a piece with a wanted one is at stake; with
// no file wanted (its names or its files still to be chosen) nothing is fetched
void Worker::freeNamesForUnwanted(Torrent &t, lt::add_torrent_params &atp, const std::vector<lt::download_priority_t> &before)
{
    if (t.leavingOnly || t.removing || !t.rec.seededPath.isEmpty() || !atp.ti || !atp.ti->is_valid())
        return;
    const lt::file_storage &fs = atp.ti->layout();
    const int n = fs.num_files();
    const auto wanted = [&](int i) {
        if (fs.pad_file_at(lt::file_index_t(i)) || fs.file_size(lt::file_index_t(i)) <= 0)
            return false;
        if (i < int(atp.file_priorities.size()))
            return atp.file_priorities[std::size_t(i)] != lt::dont_download;
        return !(atp.flags & lt::torrent_flags::default_dont_download);
    };
    bool any = false;
    for (int i = 0; i < n && !any; ++i)
        any = wanted(i);
    if (!any)
        return;
    const std::string save = atp.save_path.empty() ? t.rec.savePath.toStdString() : atp.save_path;
    QSet<int> dropping(t.swap.files.cbegin(), t.swap.files.cend());   // a drop's files: its pieces are held, it decides them
    for (const QVariant &v : t.rec.drop.value(QStringLiteral("files")).toList())
        dropping.insert(v.toInt());
    // where file k is on the disk now (the free names given in this pass included)
    const auto pathOf = [&atp, &fs, &save](int k) {
        const auto r = atp.renamed_files.find(lt::file_index_t(k));
        return r != atp.renamed_files.end()
                   ? QDir::cleanPath(QDir(QString::fromStdString(save)).filePath(QDir::fromNativeSeparators(QString::fromStdString(r->second))))
                   : QDir::cleanPath(QDir::fromNativeSeparators(QString::fromStdString(fs.file_path(lt::file_index_t(k), save))));
    };
    bool changed = false, noTimeSaid = false;
    for (int i = 0; i < n; ++i) {
        const lt::file_index_t fi(i);
        // [btaway-618] round 3: ticked while out of the session (before): looked at as when it was not wanted
        const bool tickedOut = wanted(i) && i < int(before.size()) && before[std::size_t(i)] == lt::dont_download;
        if ((wanted(i) && !tickedOut) || fs.pad_file_at(fi) || fs.file_size(fi) <= 0 || dropping.contains(i))
            continue;
        bool shares = tickedOut;   // a wanted file is written in any case
        for (const lt::piece_index_t p : {fs.map_file(fi, 0, 1).piece, fs.map_file(fi, fs.file_size(fi) - 1, 1).piece})
            for (const lt::file_slice &sl : fs.map_block(p, 0, fs.piece_size(p)))
                shares = shares || (static_cast<int>(sl.file_index) != i && sl.size > 0 && wanted(static_cast<int>(sl.file_index)));
        if (!shares)
            continue;
        const QString path = pathOf(i);
        const QFileInfo there(path);
        if (!there.exists() && !there.isSymLink())
            continue;
        // [btfix11-618] still that file AND not changed since it was noted: a file the user wrote in place (a copy over it, an
        // editor) keeps its inode (file ID) and birth time, and only its change time tells; without one, or changed: its
        // content decides below (never written into without that proof)
        const mx::FileIdentity nowId = mx::fileIdentityOf(path);
        if (nowId.known && nowId.changed == 0 && !std::exchange(noTimeSaid, true))
            qCInfo(lcBt) << "torrent" << t.id.left(8) << "its drive gives no change time: a file that is not wanted is judged by its content at every start";
        const auto unchanged = [&nowId](const QVariantMap &noted) {
            const mx::FileIdentity o = mx::FileIdentity::fromVariant(noted);
            return o.sameFile(nowId) && o.changed != 0 && nowId.changed == o.changed;
        };
        if (t.rec.absent.contains(i) && unchanged(t.rec.origins.value(i)))
            continue;   // libtorrent made it and nobody changed it since: the torrent's own
        // [btaway-618] round 5: found to be the torrent's own at an earlier start, and still that file
        if (t.rec.leftOwn.contains(i) && unchanged(t.rec.leftOwn.value(i)))
            continue;
        QString whyNot;
        static const std::map<lt::piece_index_t, lt::bitfield> noBlocks;   // [btaway-618] review r6 re-check: never in round 5
        if (leftoverIsOwn(*atp.ti, atp.have_pieces, noBlocks, i, path, pathOf, &whyNot)) {
            qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << "is not wanted; the file under its name holds the torrent's own pieces"
                                   << "and zeros where it has nothing (left by an earlier run): it keeps its name";
            if (nowId.known)
                t.rec.leftOwn.insert(i, nowId.toVariant());
            else
                t.rec.leftOwn.remove(i);
            changed = true;
            continue;
        }
        qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << ": the file under its name is not the torrent's:" << whyNot;
        t.rec.leftOwn.remove(i);
        // [btaway-618] never the name of another file of the torrent (also one not on the disk yet, or given in this pass)
        const QString to = QDir(there.absolutePath()).filePath(mx::names::freeName(there.absolutePath(), there.fileName(),
                                                                                    otherNamesIn(fs, t.rec.names, i, there.absolutePath(), save)));
        const QString rel = QDir(QString::fromStdString(save)).relativeFilePath(to);
        t.rec.names.insert(i, rel);
        atp.renamed_files[fi] = QDir::toNativeSeparators(rel).toStdString();
        t.rec.absent.remove(i);
        t.rec.origins.remove(i);
        if (tickedOut) {
            qCWarning(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << "was ticked while the torrent waited and a file it did not make is under its name:"
                                      << "it is downloaded as" << userText(QFileInfo(to).fileName()) << "; the other file is not touched";
        } else {
            t.rec.freeNamed.insert(i);
            qCWarning(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << "is not wanted and a file it did not make is under its name:"
                                      << "the torrent's file is" << userText(QFileInfo(to).fileName())
                                      << "now (if it is wanted later it is downloaded under that name); the other file is not touched";
        }
        changed = true;
    }
    if (changed)
        persistRecord(t);
}

// [iss-9] the next batch of the library seeds of the last session. The next one follows when libtorrent has
// added these (their add alerts are here): libtorrent's own queue never holds more than a batch, so a
// change of the settings (going online: listening) or a torrent the user adds meanwhile waits for one batch
// at most, and the main thread gets one batch of snapshots at a time
void Worker::restoreLibraryBatch()
{
    m_libBatchPosted = false;
    if (!m_ses || !m_libInFlight.isEmpty() || m_libQueue.empty())
        return;
    QList<RestoredSeed> items;
    QList<QPair<QString, QString>> gone;   // (seeded path, record id) of those that do not come
    std::vector<Record> batch;
    while (int(batch.size()) < kLibraryBatch && !m_libQueue.empty()) {
        Record rec = std::move(m_libQueue.front());
        m_libQueue.pop_front();
        ++m_libDone;
        if (m_libPendingIds.remove(rec.id))   // else removed meanwhile (removeTorrent())
            batch.push_back(std::move(rec));
    }
    // their files side by side: with a cold disk cache the time goes to waiting for each of them
    std::vector<RecordFiles> files(batch.size());
    {
        const QString dir = m_dataDir;
        const int parts = int(qBound(std::size_t(1), batch.size() / 8, std::size_t(8)));
        std::vector<std::future<void>> readers;
        QSet<QString> listed;   // [seed-611] one listing for the batch
        const QSet<QString> *names = folderNames(torrentsDir(dir), &listed) ? &listed : nullptr;
        for (int p = 0; p < parts; ++p)
            readers.push_back(std::async(std::launch::async, [&batch, &files, &dir, names, p, parts] {
                for (std::size_t i = std::size_t(p); i < batch.size(); i += std::size_t(parts)) {
                    ReadState rs = ReadState::Read, ts = ReadState::Read;
                    files[i].resume = readWhole(resumeFile(dir, batch[i].id), &rs, names);
                    files[i].torrent = readWhole(torrentFile(dir, batch[i].id), &ts, names);
                    files[i].torrentExists = ts != ReadState::Absent;
                    files[i].unreadable = rs == ReadState::Unreadable || ts == ReadState::Unreadable;
                }
            }));
        for (auto &r : readers)
            r.get();
    }
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const Record &rec = batch[i];
        QList<TorrentSnapshot> one;
        const Torrent *t = restoreRecord(rec, true, &one, &files[i]) && !one.isEmpty() ? find(one.first().id) : nullptr;
        if (!t) {
            gone.append(qMakePair(rec.seededPath, rec.id));
            continue;
        }
        if (!t->later)   // [iss-47] B6 one that waits for its folder is not added now
            m_libInFlight.insert(t->id);
        items.append({one.first(), t->ti, t->rec.seededPath, rec.id});
    }
    m_libBatchMs = m_clock.elapsed();
    if (!items.isEmpty() || !gone.isEmpty())
        post([sink = m_sink, items, gone] { sink->wLibraryBatch(items, gone); });
    if (m_libInFlight.isEmpty())   // none of them was added: the next batch at once
        libraryBatchLanded();
}

// [iss-9] the add alerts of the batch are here (or the batch had nothing to add)
void Worker::libraryBatchLanded()
{
    if (!m_libQueue.empty()) {
        scheduleLibraryBatch();
        return;
    }
    if (m_libTotal > 0) {
        qCInfo(lcBt) << "library seeds added:" << m_libDone << "of" << m_libTotal << "in" << (m_clock.elapsed() - m_libStartMs) << "ms";
        m_libTotal = m_libDone = 0;
        updateStatus();
    }
}

// ------------------------------------------------------------------------------------------------ persistence
bool Worker::inStreamCache(const QString &savePath) const
{
    return !m_streamDir.isEmpty() && QDir::cleanPath(savePath).startsWith(m_streamDir + QLatin1Char('/'));
}

// [ghost-618] the program tells the folder before the records are read (restoreRecord restricts in the add); told later
// (a caller of an older order, the folder changed), a stream's torrent that runs fetches nothing from now on
void Worker::setStreamCacheDir(const QString &dir)
{
    m_streamDir = dir;
    bool any = false;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.inSession || t.removing || t.streamOn || !t.ti || !t.rec.seededPath.isEmpty() || !inStreamCache(t.rec.savePath))
            continue;
        if (m_rowsKnown && m_rowIds.contains(t.id))
            continue;   // r2 a row names it (a stream kept as a download): never the stream folder's rule, in any order of calls
        t.streamOn = t.streamRestrict = t.streamByCache = true;
        t.h.prioritize_pieces(std::vector<lt::download_priority_t>(std::size_t(t.ti->num_pieces()), lt::dont_download));
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "of a stream fetches nothing until a player reads it";
        any = true;
    }
    if (any)
        applyStreamPeers();
}

void Worker::noteRunsOpenly(Torrent &t, const lt::add_torrent_params *atp)
{
    if (m_cfg.i2pOnly || !t.rec.notRun)
        return;
    // added: it runs unless it is paused by hand (paused and auto-managed is queued: libtorrent starts it by itself)
    if (atp && (atp->flags & lt::torrent_flags::paused) && !(atp->flags & lt::torrent_flags::auto_managed))
        return;
    t.rec.notRun = false;
    persistRecord(t);
}

void Worker::persistRecord(const Torrent &t, bool synced)
{
    // [seed-611] a torrent being removed has no record any more (deletePersisted): nothing writes it again, also not a
    // late look at its files (settleOrigins after a flush that was asked for before the removal). A record written then
    // stayed alone, without resume data or .torrent, and failed at every later start
    if (t.removing) {
        qCDebug(lcBt) << "record of" << t.id << "not written: it is being removed";
        return;
    }
    const QByteArray json = QJsonDocument(QJsonObject::fromVariantMap(t.rec.toVariant())).toJson(QJsonDocument::Indented);
    QString err;
    if (writeFileAtomic(recordFile(m_dataDir, t.id), json, &err, synced && !librarySeed(t)))
        writtenNow(t.id, kUnwrittenRecord);
    else
        unwritten(t.id, kUnwrittenRecord, err);
}

// [small-611] see m_unwritten. Said once per torrent, and once when all of it is written
void Worker::unwritten(const QString &id, int what, const QString &err)
{
    auto it = m_unwritten.find(id);
    if (it != m_unwritten.end()) {   // tried again already, on its own time: with the newest state then
        it->what |= what;
        ++it->failed;
        return;
    }
    Unwritten u;
    u.what = what;
    u.dueMs = m_clock.elapsed() + 1000;
    m_unwritten.insert(id, u);
    const char *name = what == kUnwrittenRecord ? "record" : what == kUnwrittenResume ? "resume data" : ".torrent";
    qCWarning(lcBt) << "cannot write the" << name << "of" << id << userPathsIn(err) << ": tried again in 1 s, 5 s, then every 30 s";
}

void Worker::writtenNow(const QString &id, int what)
{
    auto it = m_unwritten.find(id);
    if (it == m_unwritten.end() || !(it->what & what))
        return;
    it->what &= ~what;
    if (what == kUnwrittenResume)
        it->resume.clear();
    if (it->what)
        return;
    qCInfo(lcBt) << "torrent" << id << "is written now; failed writes before:" << it->failed;
    m_unwritten.erase(it);
}

void Worker::retryUnwritten(bool closing)
{
    if (m_unwritten.isEmpty())
        return;
    QElapsedTimer spent;
    spent.start();
    for (;;) {
        const qint64 now = m_clock.elapsed();
        const QStringList ids = m_unwritten.keys();
        for (const QString &id : ids) {
            Torrent *t = find(id);
            if (!t || t->removing) {   // removed meanwhile: what it left goes with it, nothing comes back
                m_unwritten.remove(id);
                qCInfo(lcBt) << "torrent" << id << "is gone: what could not be written of it is not written any more";
                continue;
            }
            auto it = m_unwritten.find(id);
            if (!closing && now < it->dueMs)
                continue;
            it->dueMs = now + (it->rounds == 0 ? 5000 : 30000);
            ++it->rounds;
            const Unwritten u = *it;   // the writes below change m_unwritten
            if (u.what & kUnwrittenRecord)
                persistRecord(*t);   // as it is now
            if ((u.what & kUnwrittenTorrent) && t->torrentFileWritten) {   // its resume data carries the metadata now
                writtenNow(id, kUnwrittenTorrent);
            } else if (u.what & kUnwrittenTorrent) {
                if (m_ses) {
                    writeTorrentFileNow(*t);
                } else if (auto w = m_unwritten.find(id); w != m_unwritten.end()) {   // the session has ended: no handle to take it from
                    qCWarning(lcBt) << "the .torrent of" << id << "is not written: the session has ended";
                    w->what &= ~kUnwrittenTorrent;
                    if (!w->what)
                        m_unwritten.erase(w);
                }
            }
            if (!(u.what & kUnwrittenResume))
                continue;
            if (!closing && m_ses && t->inSession) {
                t->resumeDirty = true;
                requestResume(*t, true);   // taken now; writeResume() says how it went
            } else if (!u.resume.isEmpty()) {   // the close: the last one taken (by saveAllResume) is the newest
                QString err;
                if (writeFileAtomic(resumeFile(m_dataDir, id), u.resume, &err, u.resumeSynced)) {
                    const bool vouch = std::exchange(t->rec.resumeForeign, false);   // [readd-617] r8 as writeResume()
                    if (u.resumeClearsNames && (!t->rec.wantFiles.isEmpty() || t->rec.namesRun)) {   // as writeResume()
                        keepWish(t->rec);
                        t->rec.wantFiles.clear();
                        t->rec.namesRun = 0;
                        persistRecord(*t);
                    } else if (vouch) {
                        persistRecord(*t);
                    }
                    writtenNow(id, kUnwrittenResume);
                }
            } else {
                writtenNow(id, kUnwrittenResume);   // nothing taken to write (it waits for its names: none is written then)
            }
        }
        if (!closing || m_unwritten.isEmpty() || spent.elapsed() >= 1000)
            break;
        QThread::msleep(quint64(qMin<qint64>(200, 1000 - spent.elapsed())));
    }
    if (closing && !m_unwritten.isEmpty()) {
        qCWarning(lcBt) << "at the close," << m_unwritten.size() << "torrents could not be written in 1 s:" << m_unwritten.keys();
        m_unwritten.clear();
    }
}

// [readd-617] r7: see m_unremoved
QString Worker::goneFile(const QString &id) const
{
    return torrentsDir(m_dataDir) + QLatin1Char('/') + id + QStringLiteral(".gone");
}

void Worker::removeOrLater(const QString &id, const QString &path)
{
    QString err;
    if (removeFileChecked(path, &err))
        return;
    auto it = m_unremoved.find(id);
    if (it != m_unremoved.end()) {
        if (!it->paths.contains(path))
            it->paths << path;
        return;
    }
    Unremoved u;
    u.paths << path;
    u.dueMs = m_clock.elapsed() + 1000;
    m_unremoved.insert(id, u);
    // a stop before it is removed must not bring the torrent back: the mark (a new file, which a held one does not stop).
    // [readd-617] r8: it holds what the record being removed is (settleGone decides by it, never by a file's time): the
    // SHA-1 of its bytes, "none" when it is gone already (the removal takes the record first), nothing when it is there
    // and cannot be read (a holder that shares no reading)
    QByteArray mark("removed\n");
    const QString record = recordFile(m_dataDir, id);
    ReadState rs = ReadState::Read;
    const QByteArray bytes = readWhole(record, &rs);
    if (rs == ReadState::Absent)
        mark += "record none\n";
    else if (rs == ReadState::Read)
        mark += "record " + QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex() + '\n';
    if (!writeFileAtomic(goneFile(id), mark, nullptr, true))
        qCWarning(lcBt) << "torrent" << id << "the mark that it was removed cannot be written: a stop before its files go may restore it";
    qCWarning(lcBt) << "cannot remove what is left of the removed torrent" << id << userPathsIn(err) << ": tried again in 1 s, 5 s, then every 30 s, never restored meanwhile";
}

void Worker::forgetGone(const QString &id)
{
    m_unremoved.remove(id);
    // [readd-617] r8: a mark that stays changes nothing: the record of this add has other bytes than the one it names
    // (Record::addKey), settleGone keeps it, its resume data and its .torrent
    removeFileChecked(goneFile(id));
}

void Worker::retryUnremoved(bool closing)
{
    if (m_unremoved.isEmpty())
        return;
    const qint64 now = m_clock.elapsed();
    const QStringList ids = m_unremoved.keys();
    for (const QString &id : ids) {
        if (const Torrent *t = find(id); t && !t->removing) {   // added again: the files under its name are the add's
            forgetGone(id);
            continue;
        }
        auto it = m_unremoved.find(id);
        if (!closing && now < it->dueMs)
            continue;
        it->dueMs = now + (it->rounds == 0 ? 5000 : 30000);
        ++it->rounds;
        QStringList left;
        for (const QString &p : std::as_const(it->paths))
            if (!removeFileChecked(p))
                left << p;
        if (left.isEmpty()) {
            removeFileChecked(goneFile(id));
            qCInfo(lcBt) << "torrent" << id << "what was left of it is removed now; failed removals before:" << it->failed;
            m_unremoved.erase(it);
        } else {
            it->paths = left;
            ++it->failed;
        }
    }
    if (closing && !m_unremoved.isEmpty()) {
        const int left = int(m_unremoved.size());
        qCWarning(lcBt) << "at the close," << left << "removed torrents still have files that cannot be removed: they go at the next start";
        m_unremoved.clear();
    }
}

// [readd-617] r7: at the start, before the records are read: a torrent removed in an earlier session whose files could
// not all be removed then (its <id>.gone): what is left goes now (else later, removeOrLater), and its record is not
// restored. r8: decided by content, never by the time of a file (a file system that keeps times to 1 or 2 s, a clock set
// back): the record is the removed one only when its bytes have the SHA-1 the mark holds. Any other record is a later
// add's (an add of the id whose removal of the mark failed, forgetGone): it, its resume data and its .torrent stay, the
// mark goes. No record: its resume data and .torrent go. A mark that cannot be read or holds no SHA-1 (the record could
// not be read at the removal): the record is restored. A removed torrent that comes back is seen and can be removed
// again (a removal of a torrent whose rename runs is in its record, the start removes it again); a later add whose
// record were taken would be lost without a word. Only names of a torrent (40 or 64 hex digits, as the records)
QSet<QString> Worker::settleGone()
{
    static const QRegularExpression goneName(QStringLiteral("^([0-9a-f]{40}|[0-9a-f]{64})\\.gone$"));
    QSet<QString> gone;
    const QDir d(torrentsDir(m_dataDir));
    for (const QString &fn : d.entryList({QStringLiteral("*.gone")}, QDir::Files).filter(goneName)) {
        const QString id = QFileInfo(fn).completeBaseName();
        const QString markPath = d.filePath(fn);
        ReadState ms = ReadState::Read, rs = ReadState::Read;
        const QByteArray mark = readWhole(markPath, &ms);
        QByteArray named;   // the SHA-1 (hex) of the removed record, "none", or empty: not known
        for (const QByteArray &line : mark.split('\n'))
            if (line.startsWith("record "))
                named = line.mid(7).trimmed();
        const QByteArray rec = readWhole(recordFile(m_dataDir, id), &rs);
        if (rs == ReadState::Unreadable) {   // not restored now either (loadPersisted): decided at the next start
            gone.insert(id);
            qCWarning(lcBt) << "torrent" << id << "was removed before and its record cannot be read now: it stays with its mark, decided at the next start";
            continue;
        }
        if (rs == ReadState::Read) {
            const bool theRemoved = !named.isEmpty() && named != "none" && named == QCryptographicHash::hash(rec, QCryptographicHash::Sha1).toHex();
            if (!theRemoved) {
                if (named.isEmpty())
                    qCWarning(lcBt) << "torrent" << id << "was removed before, and what its record was then is not known: it is restored";
                else
                    qCInfo(lcBt) << "torrent" << id << "was removed before and added again since: the add stays";
                removeFileChecked(markPath);
                continue;
            }
        }
        gone.insert(id);
        qCInfo(lcBt) << "torrent" << id << "was removed before and its files could not all go then: they go now";
        removeOrLater(id, recordFile(m_dataDir, id));
        removeOrLater(id, resumeFile(m_dataDir, id));
        removeOrLater(id, torrentFile(m_dataDir, id));
        if (!m_unremoved.contains(id))
            removeFileChecked(markPath);
    }
    return gone;
}

void Worker::deletePersisted(const QString &id, bool keepRecord, bool keepLeftNames)
{
    if (!keepRecord) {   // [readd-617] r4: kept for an add that writes its own over it (removeTorrent)
        // [readd-617] r7: each removal checked (removeOrLater): on Windows one that another program holds is removed later
        removeOrLater(id, recordFile(m_dataDir, id));
        removeOrLater(id, resumeFile(m_dataDir, id));
        removeOrLater(id, torrentFile(m_dataDir, id));
        if (!keepLeftNames)   // [readd-617] r5: written by this removal for the next add of the id (writeLeftNames)
            removeOrLater(id, leftNamesFile(id));
    }
    const bool stamped = m_rowStamps.remove(id) > 0, pending = m_rowlessPending.remove(id);
    if (stamped || pending)   // [seed-611] its note goes with the next write
        rowlessChanged();
    m_unsharedFile.remove(id);
    QFile::remove(sidecarFile(id));   // [frag-611] a drop's sidecar ends with its torrent
}

// [iss-12] A torrent held at its metadata (namesHeld) writes no resume data until its names are in effect: its
// .torrent is written now, so a stop meanwhile does not fetch the metadata again (restoreRecord() takes it)
void Worker::writeTorrentFileNow(Torrent &t)
{
    if (t.torrentFileWritten || !t.ti || !t.inSession)
        return;
    try {
        lt::add_torrent_params p;
        p.ti = std::make_shared<lt::torrent_info>(*t.ti);
        for (const lt::announce_entry &ae : t.h.trackers()) {
            p.trackers.push_back(ae.url);
            p.tracker_tiers.push_back(ae.tier);
        }
        for (const std::string &u : t.h.url_seeds())
            p.url_seeds.push_back(u);
        const std::vector<char> tf = lt::write_torrent_file_buf(p, {});
        QString err;
        if (writeFileAtomic(torrentFile(m_dataDir, t.id), toBytes(tf), &err)) {
            t.torrentFileWritten = true;
            writtenNow(t.id, kUnwrittenTorrent);
        } else {
            unwritten(t.id, kUnwrittenTorrent, err);   // [small-611] a stop meanwhile would fetch the metadata again
        }
    } catch (const std::exception &e) {
        qCInfo(lcBt) << "cannot export .torrent for" << t.id << e.what();   // the resume data has it once it is written
    }
}

void Worker::requestResume(Torrent &t, bool infoDict)
{
    if (!t.inSession || t.removing || (librarySeed(t) && !t.resumeDirty))   // [lt-1]
        return;
    // [iss-12] the priorities it has while its names are decided are not its own: the resume data on the disk
    // stays the one from before its metadata (the next start holds it again, Record::namesDecided)
    if (t.namesHeld)
        return;
    lt::resume_data_flags_t f = lt::torrent_handle::flush_disk_cache;
    if (infoDict)
        f |= lt::torrent_handle::save_info_dict;
    t.h.save_resume_data(f);
    ++m_resumePending;
    ++t.resumeAsked;   // [frag-611]
    t.lastResumeMs = m_clock.elapsed();
}

void Worker::writeResume(const lt::add_torrent_params &p0)
{
    const QString id = hexId(p0.ti ? p0.ti->info_hashes() : p0.info_hashes);
    Torrent *t = find(id);
    if (!t || t->removing || t->namesHeld)   // [iss-12] see requestResume()
        return;
    // [frag-611] out of the session for a drop of files: a save asked before is of the torrent before the edit (its
    // edited resume data is on the disk already)
    if (t->swap.step == Torrent::Swap::Removing || t->swap.step == Torrent::Swap::Adding)
        return;
    lt::add_torrent_params p = p0;
    if (p.ti && !t->torrentFileWritten) {
        try {
            const std::vector<char> tf = lt::write_torrent_file_buf(p, {});
            writeFileAtomic(torrentFile(m_dataDir, id), toBytes(tf));
            t->torrentFileWritten = true;
        } catch (const std::exception &e) {
            qCInfo(lcBt) << "cannot export .torrent for" << id << e.what();
            t->torrentFileWritten = true;   // keep it in the fastresume instead
        }
    }
    p.piece_priorities.clear();   // reservations are not persisted
    if (t->unsureHold) {   // [i77c-618] saved as it was before the hold
        if (t->unsureRan)
            p.flags &= ~lt::torrent_flags::paused;
        if (t->unsureAuto)
            p.flags |= lt::torrent_flags::auto_managed;
    }
    if (t->guard.judged) {   // [ghost-618] r4 nor the guard's hold: it is not a pause of the user (the next start judges again)
        if (t->guard.paused)
            p.flags &= ~lt::torrent_flags::paused;
        if (t->guard.autoManaged)
            p.flags |= lt::torrent_flags::auto_managed;
    }
    // [btfix11-618] nor the upload-only hold of a finished one, which took auto_managed (the next start holds it again): a queued
    // one saved "paused, not auto-managed" came back paused after a crash. Also a save asked under the hold and answered after
    // it (heldSaves), unless it was stopped meanwhile
    if ((t->uploadHold ? t->holdAuto && t->stoppedFor == Torrent::Stopped::No : t->resumeGot < t->heldSaves && !whyNotRun(*t, Ask::Note)) && finishedWithRow(t->rec) && !t->rec.seedPaused)
        p.flags |= lt::torrent_flags::auto_managed;
    // [iss-12] the priorities given when its names were decided reach libtorrent's own list only after a disk job: a
    // resume data taken before that would keep every file at 0
    if (t->prioGiven && p.ti && t->filePrio.size() == std::size_t(p.ti->num_files()))
        p.file_priorities = t->filePrio;
    // [lt-1] the resume data of a complete torrent claims every piece, also those libtorrent still holds in
    // its memory: not claimed before they are written
    for (const int i : t->unwritten)
        if (i < int(p.have_pieces.size()))
            p.have_pieces.clear_bit(lt::piece_index_t(i));
    const bool again = !t->unwritten.empty();
    // [safe-1] the pieces this resume data claims were finished before it was taken: their files are
    // synced to the disk now, so the resume file never claims a piece a power cut can take away
    // [lt-1] only the files that got something since: a sync costs 10 ms and more on a hard disk, and a
    // torrent can have thousands of files
    if (const auto ti = t->ti ? t->ti : t->h.torrent_file(); ti && !librarySeed(*t)) {
        // [eng-1] test seam (tst_bt_restart): MX_TEST_RESUME_MID_CHECK=k makes resume data that claims nothing while
        // every file is still to be synced read as taken in the middle of a check that found its first k pieces: what
        // libtorrent writes when it handles the save asked for at the add late, on a busy machine
        if (Q_UNLIKELY(qEnvironmentVariableIsSet("MX_TEST_RESUME_MID_CHECK")) && t->syncAll && p.have_pieces.none_set()
            && p.unfinished_pieces.empty() && !(p.flags & lt::torrent_flags::seed_mode)) {
            const int k = qBound(1, qEnvironmentVariableIntValue("MX_TEST_RESUME_MID_CHECK"), qMax(1, ti->num_pieces() - 1));
            p.have_pieces.clear();
            p.have_pieces.resize(k, true);
            qCWarning(lcBt) << "MX_TEST_RESUME_MID_CHECK: resume data taken as if" << k << "pieces were checked";
        }
        // a piece that is finished but not written yet is not claimed: it stays for the next time
        std::set<int> claimed;
        for (const int i : t->unsynced)
            if (i < int(p.have_pieces.size()) && p.have_pieces[lt::piece_index_t(i)])
                claimed.insert(i);
        if (t->syncAll && p.have_pieces.none_set() && p.unfinished_pieces.empty() && !(p.flags & lt::torrent_flags::seed_mode)) {
            // [eng-1] it claims nothing (seed mode would claim every piece): nothing to sync yet, every file is
            // synced with the first resume data that claims something. A torrent added over files already there
            // saved at its add, before its check found them, and synced every file then and again after the check
        } else if (t->syncAll) {
            // [eng-1] each file once per check, whatever the order of the saves and the check: libtorrent takes a save
            // asked for at the add after the check found some pieces when the machine is busy, and that save claims them
            for (const QString &f : payloadFiles(*ti, t->rec.names, p.save_path))
                if (!t->syncedInCheck.contains(f)) {
                    durable::syncPath(f);
                    t->syncedInCheck.insert(f);
                }
            t->syncAll = false;
            if (!t->inCheck)
                t->syncedInCheck.clear();
        } else {
            std::set<int> pieces = claimed;
            for (const auto &u : p.unfinished_pieces)
                pieces.insert(static_cast<int>(u.first));
            const lt::file_storage &fs = ti->layout();
            std::set<lt::file_index_t> files;
            for (const int i : pieces)
                if (i >= 0 && i < ti->num_pieces())
                    for (const lt::file_slice &s : fs.map_block(lt::piece_index_t(i), 0, fs.piece_size(lt::piece_index_t(i))))
                        if (!fs.pad_file_at(s.file_index))
                            files.insert(s.file_index);
            for (const lt::file_index_t f : files)
                durable::syncPath(QString::fromStdString(diskPath(fs, t->rec.names, f, p.save_path)));   // [iss-12]
        }
        for (const int i : claimed)
            t->unsynced.erase(i);
    }
    // [eng-1] the mark: the pieces it claims were synced above (a library seed syncs nothing: no mark). Only resume data
    // libtorrent takes as it is: a bitfield of every piece, or seed mode. Without one (it claims nothing) libtorrent checks
    // every file at the next add and what it finds was not synced; a shorter one (taken in the middle of a check) makes
    // it check the rest. Neither is trusted then: the pieces found are synced with the next resume data
    const auto info = p.ti ? p.ti : (t->ti ? t->ti : t->h.torrent_file());   // the save does not always carry it
    const bool whole = (p.flags & lt::torrent_flags::seed_mode)
                       || (info && !p.have_pieces.empty() && p.have_pieces.size() >= info->num_pieces());
    lt::entry e = lt::write_resume_data(p);
    if (!librarySeed(*t) && whole)
        e[kSyncedKey] = lt::entry::integer_type(1);
    // [frag-611] a drop of files in effect (bt_drop.cpp): the resume data belongs to it, a start takes it up
    if (const QString mark = t->rec.drop.value(QStringLiteral("mark")).toString(); !mark.isEmpty() && !t->rec.drop.value(QStringLiteral("check")).toBool())
        e["octomx-drop"] = mark.toStdString();
    std::vector<char> buf;
    lt::bencode(std::back_inserter(buf), e);
    QString err;
    if (!writeFileAtomic(resumeFile(m_dataDir, id), toBytes(buf), &err, !librarySeed(*t))) {
        unwritten(id, kUnwrittenResume, err);   // [small-611] asked again (resumeDirty), kept for the close
        Unwritten &u = m_unwritten[id];
        u.resume = toBytes(buf);
        u.resumeSynced = !librarySeed(*t);
        u.resumeClearsNames = p.ti && t->rec.namesDecided;
        t->resumeDirty = true;
        return;
    }
    writtenNow(id, kUnwrittenResume);
    const bool vouch = std::exchange(t->rec.resumeForeign, false);   // [readd-617] r8: its own is there now
    // [btaway-618] round 6: the files wanted as this resume data has them, also in the record (Record::wish): a start
    // without this resume data (lost, or older than the record) adds it with them, not with every file
    bool wishNow = false;
    if (p.ti && t->rec.namesDecided && !t->namesHeld) {
        const lt::file_storage &fs = p.ti->layout();
        QList<int> wish;
        for (int i = 0; i < fs.num_files(); ++i)
            if (!fs.pad_file_at(lt::file_index_t(i))
                && (std::size_t(i) >= p.file_priorities.size() || p.file_priorities[std::size_t(i)] != lt::dont_download))
                wish << i;
        if (!t->rec.wishKnown || t->rec.wish != wish) {
            t->rec.wish = wish;
            t->rec.wishKnown = true;
            wishNow = true;
        }
    }
    if (p.ti && t->rec.namesDecided && (!t->rec.wantFiles.isEmpty() || t->rec.namesRun)) {
        keepWish(t->rec);           // [btaway-618] round 6
        t->rec.wantFiles.clear();   // [iss-12] its priorities are in the resume data now (see restoreRecord())
        t->rec.namesRun = 0;        // and its run state
        persistRecord(*t);
    } else if (vouch) {
        persistRecord(*t);
    } else if (wishNow) {
        persistRecord(*t, false);   // the wish alone: not synced (this resume data holds it too)
    }
    t->resumeDirty = again;
}

void Worker::saveSeedUploads(bool exact)
{
    auto note = [this](const Torrent &t, qint64 sent) {
        if (!librarySeed(t) || t.removing || sent <= m_seedUploads.value(t.id))
            return;
        m_seedUploads.insert(t.id, sent);
        m_seedUploadsDirty = true;
    };
    if (exact) {
        for (const lt::torrent_status &st : m_ses->get_torrent_status([](const lt::torrent_status &s) { return s.all_time_upload > 0; }))
            if (const Torrent *t = find(st.handle))
                note(*t, st.all_time_upload);
    } else {
        for (const auto &kv : m_t)
            if (kv.second.haveStatus)
                note(kv.second, kv.second.st.all_time_upload);
    }
    if (!m_seedUploadsDirty)
        return;
    QJsonObject o;
    for (auto it = m_seedUploads.cbegin(); it != m_seedUploads.cend(); ++it)
        o.insert(it.key(), double(it.value()));
    QString err;
    if (writeFileAtomic(seedUploadsFile(m_dataDir), QJsonDocument(o).toJson(QJsonDocument::Compact), &err))
        m_seedUploadsDirty = false;
    else
        qCWarning(lcBt) << "cannot write what the shared files uploaded:" << err;
}

void Worker::saveSessionState()
{
    accountUnrestorable();   // [seed-611] every 5 minutes: a crash loses at most that much of the running time
    if (!m_ses)
        return;
    saveSeedUploads(true);   // [lt-1]
    try {
        const lt::session_params sp = m_ses->session_state(lt::session_handle::save_dht_state);
        const std::vector<char> buf = lt::write_session_params_buf(sp, lt::session_handle::save_dht_state);
        writeFileAtomic(sessionFile(m_dataDir), toBytes(buf));
    } catch (const std::exception &e) {
        qCWarning(lcBt) << "cannot save session state:" << e.what();
    }
}

int Worker::saveAllResume(int timeoutMs, bool all)
{
    if (!m_ses)
        return 0;
    int n = 0;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.inSession || t.removing)
            continue;
        if (librarySeed(t) ? !t.resumeDirty : (!all && t.haveStatus && !needSave(t.st) && !t.resumeDirty))
            continue;
        saveForQuit(t);
        ++n;
    }
    QElapsedTimer el;
    el.start();
    if (m_testResumeLost)
        ++m_resumePending;   // [i77c-618] tests
    // [i77c-618] "Close now" meanwhile (hurry()) shortens the wait
    const auto limit = [&] {
        const int h = m_hurryMs.load();
        return h > 0 ? qMin(timeoutMs, h) : timeoutMs;
    };
    while (m_resumePending > 0 && el.elapsed() < limit()) {
        m_ses->wait_for_alert(lt::milliseconds(100));
        drainAlerts();
    }
    if (m_resumePending > 0)
        qCWarning(lcBt) << m_resumePending << "resume data requests did not finish in" << limit() << "ms";
    m_resumePending = 0;
    for (auto &kv : m_t)
        kv.second.saveAfterFlush = false;
    return n;
}

// [lt-1] what libtorrent holds in memory (verified pieces, parts of pieces) is written first: resume data
// claims only what was written, so all of that would be downloaded again
void Worker::saveForQuit(Torrent &t)
{
    if (t.saveAfterFlush)
        return;
    if (!t.ti || librarySeed(t) || !t.haveStatus || !t.st.has_metadata || isChecking(t.st.state) || (t.st.is_seeding && t.unwritten.empty())) {
        requestResume(t, true);
        return;
    }
    t.saveAfterFlush = true;   // cache_flushed_alert asks for the resume data
    ++m_resumePending;
    fence(t);
}

void Worker::periodicSave()
{
    saveSeedUploads(false);   // [lt-1]
    if (m_clock.elapsed() - m_tracesSavedMs >= 5 * 60000)   // [iss-47] at most every 5 minutes, and at the end
        saveTraces(false);
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (t.inSession && !t.removing && t.haveStatus && ((needSave(t.st) && !librarySeed(t)) || t.resumeDirty))
            requestResume(t, true);
    }
}

// ------------------------------------------------------------------------------------------------ online/offline/config
lt::settings_pack Worker::currentPack() const
{
    return makeSettingsPack(m_cfg, m_online, m_port, m_userNodes, m_downBps, m_upBps);
}

void Worker::applySettingsNow()
{
    if (m_ses)
        m_ses->apply_settings(currentPack());
}

void Worker::applyPeerClassFilter()
{
    if (!m_ses)
        return;
    lt::ip_filter f;
    const std::uint32_t global = 1u << static_cast<std::uint32_t>(lt::session::global_peer_class_id);
    const std::uint32_t local = 1u << static_cast<std::uint32_t>(lt::session::local_peer_class_id);
    f.add_rule(lt::make_address("0.0.0.0"), lt::make_address("255.255.255.255"), global);
    f.add_rule(lt::make_address("::"), lt::make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"), global);
    if (!m_cfg.limitLan) {
        // libtorrent's default: LAN peers are only in the (unlimited) local class
        const char *v4[][2] = {{"10.0.0.0", "10.255.255.255"}, {"172.16.0.0", "172.31.255.255"},
                               {"192.168.0.0", "192.168.255.255"}, {"169.254.0.0", "169.254.255.255"},
                               {"127.0.0.0", "127.255.255.255"}};
        for (auto &r : v4)
            f.add_rule(lt::make_address(r[0]), lt::make_address(r[1]), local);
        f.add_rule(lt::make_address("fe80::"), lt::make_address("febf:ffff:ffff:ffff:ffff:ffff:ffff:ffff"), local);
        f.add_rule(lt::make_address("::1"), lt::make_address("::1"), local);
    }
    m_ses->set_peer_class_filter(f);
    // [net-3] the upload slots (bt/maxUploads, bt/maxUploadsPerTorrent) count LAN peers too: libtorrent's
    // local class ignores unchoke slots by default, which let any number of LAN peers download at once
    lt::peer_class_info local_info = m_ses->get_peer_class(lt::session::local_peer_class_id);
    if (local_info.ignore_unchoke_slots) {
        local_info.ignore_unchoke_slots = false;
        m_ses->set_peer_class(lt::session::local_peer_class_id, local_info);
    }
}

void Worker::goOnline(const Config &cfg)
{
    if (!m_ses)
        return;
    const bool portChanged = cfg.listenPort != m_cfg.listenPort || cfg.randomizePorts != m_cfg.randomizePorts;
    const QStringList oldAuto = m_cfg.autoTrackers;
    m_cfg = cfg;
    if (portChanged)
        m_port = listenPortFor(cfg);
    applyAutoTrackersToAll(oldAuto);   // [iss-4]
    m_online = true;
    m_listenSinceMs = m_clock.elapsed();
    applySettingsNow();
    applyPeerClassFilter();
    m_ses->resume();
    qCInfo(lcBt) << "session online, listen" << userText(qs(currentPack().get_str(lt::settings_pack::listen_interfaces)));
    updateStatus();
}

void Worker::beginOffline()
{
    if (!m_ses)
        return;
    m_ses->pause();   // [safe-1] no more pieces arrive: the resume data saved now is the last word
    int n = 0;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.inSession || t.removing || (librarySeed(t) && !t.resumeDirty))
            continue;
        saveForQuit(t);
        ++n;
    }
    m_quitSaving = m_resumePending > 0;
    qCInfo(lcBt) << "quit: the session is paused, saving the resume data of" << n << "torrents";
}

void Worker::goOffline(int timeoutMs, bool ending)
{
    flushRowless();   // [seed-611] the rows that went just now: their notes, one write
    accountUnrestorable();   // [seed-611]
    if (!m_ses)
        return;
    m_ses->pause();   // [safe-1] first: nothing changes after the resume data below is taken
    saveTraces(true);   // [iss-47]
    const int n = saveAllResume(timeoutMs, true);
    if (!ending)
        settleForClose();   // [frag-611] after the last flush (the end looks after the session's end: teardown)
    m_quitSaving = false;
    saveSessionState();
    m_online = false;
    applySettingsNow();
    m_listen.clear();
    m_listenPort = 0;
    m_dhtNodes = 0;
    qCInfo(lcBt) << "session offline; saved resume data of" << n << "torrents";
    updateStatus();
}

bool Worker::teardown(int timeoutMs, int endLimitMs)
{
    cancelProof(QString());   // [btaway-618] round 8: its thread joined (it stops at its next piece)
    QElapsedTimer spent;   // [readd-617] r3: the waits for the resume data and for the steps re-adds wait for share it
    spent.start();
    flushRowless();   // [seed-611]
    accountUnrestorable();
    if (!m_ses)
        return true;
    if (m_online) {
        goOffline(timeoutMs, true);
    } else {
        saveAllResume(timeoutMs, false);
        saveSessionState();
    }
    waitForReaddSteps(m_testEndWaitMs >= 0 ? m_testEndWaitMs : timeoutMs, spent);   // [readd-617] r3: a rename or drop a re-add waits for ends first
    persistWaitingReadds();   // [readd-617] after the last resume data of the one before
    markForEnd();   // [frag-611] the files to look at once the session has ended
    if (m_tick)
        m_tick->stop();
    if (m_saveTimer)
        m_saveTimer->stop();
    if (m_writtenTimer)
        m_writtenTimer->stop();
    if (m_stateTimer)
        m_stateTimer->stop();
    testLetKeptGo();   // [readd-617] r4 tests
    m_ses->set_alert_notify([] {});
    QElapsedTimer el;
    el.start();
    // [i2p-3] the session's threads end in a thread of their own, waited for up to endLimitMs. Nothing of the
    // session points into this worker any more (the alert notification is empty, the pacing state is shared)
    m_sesMain = nullptr;   // [limit-617] r3
    auto proxy = std::make_unique<lt::session_proxy>(m_ses->abort());
    m_ses.reset();   // does not wait while the proxy lives
    std::promise<void> ended;
    std::future<void> done = ended.get_future();
    std::thread([p = std::move(proxy), e = std::move(ended)]() mutable {
        p.reset();   // waits for the session's threads
        e.set_value();
    }).detach();
    const bool inTime = done.wait_for(std::chrono::milliseconds(qMax(0, endLimitMs))) == std::future_status::ready;
    if (inTime)
        qCInfo(lcBt) << "session destroyed in" << el.elapsed() << "ms";
    else
        qCWarning(lcBt) << "the session did not end in" << endLimitMs << "ms (an I2P router that does not answer?), left to end by itself";
    if (inTime)
        settleAfterEnd();   // [frag-611] nothing of libtorrent writes any more
    retryUnwritten(true);   // [small-611] what could not be written, once more (at most 1 s)
    retryUnremoved(true);   // [readd-617] r7
    m_sinkObj = nullptr;
    return inTime;
}

void Worker::applyConfig(const Config &cfg)
{
    const bool portChanged = cfg.listenPort != m_cfg.listenPort || cfg.randomizePorts != m_cfg.randomizePorts;
    const bool lanChanged = cfg.limitLan != m_cfg.limitLan;
    const Config old = m_cfg;
    m_cfg = cfg;
    if (portChanged)
        m_port = listenPortFor(cfg);
    // [iss-10] issue #38: libtorrent reads the tunnel settings only when it opens its SAM session, which it does when
    // the bridge's address changes: no address for a moment, then the same one, and the session opens with the new
    // tunnels (the I2P peers of this session are dropped and found again)
    // [i2p-616] the user closes the SAM session there was (other tunnels, another bridge, I2P off): the two failures that
    // come of it, its acceptor's and its own, are not counted (i2pListenFailed)
    if (!old.i2pHost.isEmpty() && (old.i2pHost != cfg.i2pHost || old.i2pPort != cfg.i2pPort || old.i2pTunnels != cfg.i2pTunnels)) {
        m_i2pUserReopenMs = m_clock.elapsed();
        m_i2pUserReopenSpare = 2;
        m_i2pListenFails = 0;
    }
    if (m_ses && !old.i2pHost.isEmpty() && old.i2pHost == cfg.i2pHost && old.i2pPort == cfg.i2pPort && old.i2pTunnels != cfg.i2pTunnels) {
        qCInfo(lcBt).noquote() << "I2P tunnels changed, the SAM session opens again:" << QString::fromLatin1(cfg.i2pTunnels.samOptions());
        lt::settings_pack none;
        none.set_str(lt::settings_pack::i2p_hostname, std::string());
        m_ses->apply_settings(none);
    }
    applySettingsNow();
    if (lanChanged)
        applyPeerClassFilter();
    applyAutoTrackersToAll(old.autoTrackers);   // [iss-4] turned on, or the list changed
    if (old.seedRatioLimit != cfg.seedRatioLimit || old.seedTimeLimitMin != cfg.seedTimeLimitMin)
        releaseSeedLimits();   // [iss-47]
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.inSession || t.removing)   // [readd-617] r3: libtorrent may have destroyed a removed one (its handle throws)
            continue;
        if (old.maxConnectionsPerTorrent != cfg.maxConnectionsPerTorrent)
            t.h.set_max_connections(cfg.maxConnectionsPerTorrent);
        if (old.maxUploadsPerTorrent != cfg.maxUploadsPerTorrent)
            t.h.set_max_uploads(cfg.maxUploadsPerTorrent);
        if (old.pex != cfg.pex) {
            if (cfg.pex)
                t.h.unset_flags(lt::torrent_flags::disable_pex);
            else
                t.h.set_flags(lt::torrent_flags::disable_pex);
        }
    }
}

void Worker::setRateLimits(int downBps, int upBps)
{
    downBps = qMax(0, downBps);
    upBps = qMax(0, upBps);
    m_pacing->downBps.store(downBps);   // [bw-2] the pacing plugin applies it with the next block
    // [limit-617] r4 also the same limits once the main thread set libtorrent's upload limit (setUploadFromMainThread())
    if (!m_ratesStale.exchange(false) && downBps == m_downBps && upBps == m_upBps)
        return;
    m_downBps = downBps;
    m_upBps = upBps;
    if (!m_ses)
        return;
    lt::settings_pack p;
    p.set_int(lt::settings_pack::download_rate_limit, downBps);
    p.set_int(lt::settings_pack::upload_rate_limit, upBps);
    applyRatePacing(p, downBps, upBps, m_upPeers);   // [bw-2]
    m_appliedSendBuf = p.get_int(lt::settings_pack::send_buffer_watermark);
    m_ses->apply_settings(std::move(p));
}

// [bw-2] the number of peers we download from / upload to (session counters, every 100 ms): the
// in-flight amount of the limit is split among them
void Worker::updatePacingPeers(int downPeers, int upPeers, qint64 recvBytes)
{
    m_pacing->downPeers.store(qMax(1, downPeers));
    m_upPeers = qMax(1, upPeers);
    // once a second: the in-flight time follows the round trip (bt_pacing.h adaptInflight)
    const qint64 now = m_clock.elapsed();
    if (m_pacingSinceMs < 0 || m_downBps <= 0 || downPeers <= 0) {
        // no limit, or nothing requested from any peer: start again from the default next time
        if (downPeers <= 0) m_pacing->inflightMs.store(int(kInflightSec * 1000));
        m_pacingSinceMs = now;
        m_pacingRecv0 = recvBytes;
    } else {
        if (now - m_pacingSinceMs >= 1000) {
            const double rate = double(qMax<qint64>(0, recvBytes - m_pacingRecv0)) * 1000.0 / double(now - m_pacingSinceMs);
            const double k = adaptInflight(m_pacing->inflightMs.load() / 1000.0, rate, m_downBps);
            m_pacing->inflightMs.store(int(k * 1000));
            m_pacingSinceMs = now;
            m_pacingRecv0 = recvBytes;
        }
    }
    if (!m_ses || m_upBps <= 0)
        return;
    lt::settings_pack p;
    applyRatePacing(p, m_downBps, m_upBps, m_upPeers);
    const int sendBuf = p.get_int(lt::settings_pack::send_buffer_watermark);
    if (sendBuf == m_appliedSendBuf)
        return;
    m_appliedSendBuf = sendBuf;
    lt::settings_pack q;
    q.set_int(lt::settings_pack::send_buffer_watermark, sendBuf);
    m_ses->apply_settings(std::move(q));
}


void Worker::setUserNodes(const QStringList &nodes, const QStringList &trackers)
{
    const QStringList newTrackers = [&] {
        QStringList l;
        for (const QString &t : trackers)
            if (!m_userTrackers.contains(t))
                l << t;
        return l;
    }();
    m_userNodes = nodes;
    m_userTrackers = trackers;
    if (!m_ses)
        return;
    lt::settings_pack p;
    p.set_str(lt::settings_pack::dht_bootstrap_nodes,
              currentPack().get_str(lt::settings_pack::dht_bootstrap_nodes));
    m_ses->apply_settings(std::move(p));
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.inSession || t.removing || (t.ti && t.ti->priv()))   // [readd-617] r3: as applyConfig
            continue;
        for (const QString &u : newTrackers)
            if (t.rec.trackers.allows(u))   // [trk-1]
                t.h.add_tracker(lt::announce_entry(u.toStdString()));
    }
}

void Worker::addDhtNode(const QString &host, int port)
{
    if (m_ses)
        m_ses->add_dht_node({host.toStdString(), port});
}

// ------------------------------------------------------------------------------------------------ torrent commands
void Worker::addTorrent(const AddRequest &req)
{
    if (!m_ses || !req.atp)
        return;
    qint64 sentBefore = 0, atStart = 0;
    if (Torrent *old = find(req.id)) {
        if (old->gen == req.gen)
            return;   // duplicate: the facade already merged trackers
        if (!old->removing) {   // [readd-617] its removal waits (a rename, a drop): this add follows it (removeTorrent())
            if (old->readd)   // removed meanwhile (not told yet: forAdd and removeTorrent keep the order)
                old->goneAfter << old->readd->gen;
            old->readd = std::make_shared<AddRequest>(req);
            old->readdOps.clear();
            old->waitSinceMs = m_clock.elapsed();
            old->waitLogged = false;
            qCInfo(lcBt) << "torrent" << req.id.left(8) << "added again: waits until the removal of the one before is done";
            return;
        }
        // re-added while the old instance is still being removed. [readd-617] It waits in m_leaving until libtorrent has
        // let it go (its files deleted when they go), and is told then; this one goes to libtorrent after it
        // [lt-1] the count goes on
        sentBefore = qMax<qint64>(old->st.all_time_upload, old->uploadedAtStart);
        atStart = old->uploadedAtStart;
        leave(*old);
    }
    if (m_droppedSeeds.remove(req.id))
        sentBefore = atStart = m_seedUploads.value(req.id);
    Torrent &t = m_t[req.id];
    t.uploadedAtStart = atStart;
    lt::add_torrent_params atp = persistAdd(t, req, sentBefore);
    if (req.held) {
        t.later = std::make_shared<lt::add_torrent_params>(std::move(atp));
    } else if (stillLeaving(req.id)) {   // [readd-617] after the earlier add (leavingNext())
        t.later = std::make_shared<lt::add_torrent_params>(std::move(atp));
        t.afterLeaving = true;
        qCInfo(lcBt) << "torrent" << req.id.left(8) << "added again: waits until libtorrent has let the one before go";
    } else {
        sessionAdd(t, std::move(atp));   // [probe-604] (a fetch of its file list leaves first)
    }
}

// the add's record, .torrent and first resume data on the disk, and the parameters it goes to libtorrent with
// ([readd-617] also for a readd that waits at the end: persistWaitingReadds)
lt::add_torrent_params Worker::persistAdd(Torrent &t, const AddRequest &req, qint64 sentBefore)
{
    t.id = req.id;
    t.gen = req.gen;   // [readd-617]
    t.rec = req.rec;
    bookDrop(t.id);   // [i77-618] known again with its first state
    t.ti = req.atp->ti;
    keepNameRules(t);   // [readd-617] r6
    forgetGone(req.id);   // [readd-617] r7: an earlier add of the id whose files could not all be removed: they are this add's
    t.rec.addKey = QString::number(QRandomGenerator::system()->generate64(), 16);   // [readd-617] r8 (settleGone)
    // [readd-617] r8: a resume file there now is an earlier add's (its pieces, its names, its save path): never this add's.
    // One that cannot be removed (on Windows another program holds it) is named in the record before anything of the add
    // is written, so a start, also after a quit in between, never takes it (restoreRecord); the add's own resume data
    // ends that (writeResume). A retry of the removal (removeOrLater) would not hold across a quit: the mark of a removed
    // torrent keeps the files of a later add
    t.rec.resumeForeign = !removeFileChecked(resumeFile(m_dataDir, req.id));
    if (t.rec.resumeForeign)
        qCWarning(lcBt) << "torrent" << req.id.left(8) << "the resume data of an earlier add cannot be removed: never used, the files are checked at the next start";
    rebaseNames(t, req);   // [readd-617] r4
    // persist first so that a crash right now still restores the torrent ([str-1] a stream's torrent
    // too: it survives a restart of the plugin; the stream service removes it at the next start)
    const bool streamCache = inStreamCache(t.rec.savePath);
    // [frag-611] a .torrent with its names decided: the files it wants that are not on the disk now (libtorrent writes
    // nothing before this record is on the disk)
    if (req.atp->ti && req.atp->ti->is_valid() && t.rec.namesDecided && t.rec.seededPath.isEmpty() && !streamCache) {
        std::vector<lt::download_priority_t> want = req.atp->file_priorities;
        want.resize(std::size_t(req.atp->ti->num_files()),
                    (req.atp->flags & lt::torrent_flags::default_dont_download) ? lt::dont_download : lt::default_priority);
        noteAbsent(t, req.atp->ti->layout(), want, t.rec.savePath.toStdString());
    }
    persistRecord(t);
    if (!req.torrentFile.isEmpty()) {
        // [readd-617] r8: only when it is on the disk; else written again from the session (writeTorrentFileNow) or with the
        // first resume data, which carries the metadata (a start takes it from there)
        QString err;
        t.torrentFileWritten = writeFileAtomic(torrentFile(m_dataDir, req.id), req.torrentFile, &err, !librarySeed(t));
        if (!t.torrentFileWritten)
            unwritten(req.id, kUnwrittenTorrent, err);
    }
    lt::add_torrent_params atp = *req.atp;
    applyNamesAt(t, atp);   // [iss-12] the names the user gave its files, and the free names the facade decided
    // [btfix9-618] moved to the other session (I2P "only" or back: its record copied): a finished torrent with a row is
    // held as at a start (restoreRecord): upload only until its check finds it whole; not whole, it fetches nothing until
    // its row runs it (letFetch, through endUploadHold's gate)
    if (req.held && finishedWithRow(t.rec))
        holdInParams(t, atp);
    // [btfix11-618] it was stopped in the session it leaves: the mark goes along (as at a start: restoreRecord)
    if (req.held && (atp.flags & lt::torrent_flags::paused) && !(atp.flags & lt::torrent_flags::auto_managed) && !t.rec.notShared
        && (!t.holdAuto || t.rec.seedLimitReached) && !t.rec.seedPaused && t.rec.namesDecided && t.rec.seededPath.isEmpty())
        t.stoppedFor = t.rec.seedLimitReached ? Torrent::Stopped::SeedLimit : Torrent::Stopped::Paused;
    if (!t.rec.namesDecided && t.rec.seededPath.isEmpty())
        holdForNames(t, atp);   // [iss-12] a magnet link: nothing is written until its names are decided
    if (!req.namesText.isEmpty())
        m_namesText.insert(req.id, req.namesText);   // [iss-12] the engine follows the names and tells them
    atp.total_uploaded = qMax<std::int64_t>(atp.total_uploaded, sentBefore);
    if (streamCache && atp.ti) {   // [str-1] a stream fetches nothing until the engine names the pieces players read
        atp.piece_priorities.assign(std::size_t(atp.ti->num_pieces()), lt::dont_download);
        t.streamOn = t.streamRestrict = true;
    }
    if (!atp.ti || !atp.ti->priv()) {
        for (const QString &u : m_userTrackers)
            if (std::find(atp.trackers.begin(), atp.trackers.end(), u.toStdString()) == atp.trackers.end())
                atp.trackers.push_back(u.toStdString());
    }
    applyTrackerEdit(atp, req.rec.trackers);   // [trk-1]
    prepareI2p(atp, m_cfg, t.rec);   // [i2p-1] after the edit: the hidden session keeps only trackers inside I2P
    bool resumeWritten = false;
    // [readd-617] r4: one that took the names a removed add ended with has its files on the disk under them: no resume
    // data (its pieces: none) until libtorrent's own; a stop before that checks the files at the next start
    // (the one there before was removed above, or is named in the record as not this add's: [readd-617] r8)
    if (!t.rec.namesUntold) {
        try {
            resumeWritten = writeFileAtomic(resumeFile(m_dataDir, req.id), toBytes(lt::write_resume_data_buf(atp)), nullptr, !librarySeed(t));
        } catch (const std::exception &e) {
            qCWarning(lcBt) << "cannot write initial resume data" << e.what();
        }
    }
    // [readd-617] r3: not the resume data of an earlier add under this record (its pieces, its names): none is better (the
    // start then has the record and the .torrent: it checks the files). r8: removed before the record was written, or
    // named in it as not this add's (resumeForeign): a failed write leaves nothing of an earlier add that a start takes
    if (resumeWritten && t.rec.resumeForeign) {   // the add's own replaced it: the record vouches for it again
        t.rec.resumeForeign = false;
        persistRecord(t);
    }
    // [readd-617] r5: the note of left names is used (the record has the names) or of another folder (rebaseNames): it goes
    // once the add can be restored (its record and .torrent there; restoreRecord ends a note a stop left before this)
    crashSeam(6);
    QFile::remove(leftNamesFile(req.id));
    return atp;
}

// [readd-617] see m_leaving
Worker::Torrent *Worker::leavingFront(const QString &id)
{
    auto it = m_leaving.find(id);
    return it == m_leaving.end() || it->second.empty() ? nullptr : &it->second.front();
}

void Worker::leave(Torrent &t)
{
    const QString id = t.id;
    m_byHandle.erase(t.h);   // its alerts by handle are nobody's from now on
    t.waitSinceMs = 0;   // from when it is the front (leavingNext)
    m_leaving[id].push_back(std::move(t));
    m_t.erase(id);
    bookDrop(id);   // [i77-618]
    leavingNext(id);
}

// [readd-617] the removal of t is told, then those of the adds removed while they waited behind it: in the order of the
// adds, each once (the engine deletes the files of a download it removed at the first word that the torrent left)
void Worker::tellRemoved(const Torrent &t)
{
    const QString id = t.id;
    QList<quint64> gens{t.gen};
    gens << t.goneAfter;
    post([sink = m_sink, id, gens] {
        for (quint64 g : gens)
            sink->wTorrentRemoved(id, g);
    });
}

void Worker::leavingGone(const QString &id)
{
    auto it = m_leaving.find(id);
    if (it == m_leaving.end() || it->second.empty())
        return;
    Torrent &f = it->second.front();
    // [iss-12] the empty folder of a names step it was in (as for a removal without a new add, see torrent_removed_alert)
    if (const QString stage = f.stage; !stage.isEmpty() && f.naming > 0)
        QTimer::singleShot(3000, this, [stage] { QDir().rmdir(stage); });
    removeStage(f);
    qCInfo(lcBt) << "torrent" << id.left(8) << "an earlier add of it has left libtorrent";
    tellRemoved(f);
    it->second.pop_front();
    leavingNext(id);
}

// the front of m_leaving[id] that never was in libtorrent goes there now (removed with its files: they go at its add
// alert); once none is left, the newest add of the id goes to libtorrent
// [readd-617] one removed before it reached libtorrent (neverIn) is told when it is the front: after the adds before it
void Worker::leavingNext(const QString &id)
{
    auto it = m_leaving.find(id);
    while (it != m_leaving.end() && !it->second.empty()) {
        Torrent &f = it->second.front();
        if (f.neverIn) {
            tellRemoved(f);
            it->second.pop_front();
            continue;
        }
        if (f.waitSinceMs == 0)
            f.waitSinceMs = m_clock.elapsed();   // the watchdog (watchLeaving) counts from here
        if (f.later && !f.behindProbe && m_ses) {
            auto atp = std::exchange(f.later, nullptr);
            sessionAdd(f, std::move(*atp), false);
        }
        return;   // in libtorrent, or its add on the way: its alerts move it on
    }
    if (it != m_leaving.end())
        m_leaving.erase(it);
    Torrent *t = find(id);
    if (!t || !t->afterLeaving || !t->later || t->behindProbe || !m_ses)
        return;
    t->afterLeaving = false;
    auto atp = std::exchange(t->later, nullptr);
    qCInfo(lcBt) << "torrent" << id.left(8) << "added again: goes to libtorrent now";
    sessionAdd(*t, std::move(*atp), !t->removing);   // removing: added paused to delete its files
}

// [readd-617] the watchdog. What waits for libtorrent here: the front of m_leaving (its torrent_removed_alert, its
// torrent_deleted_alert or torrent_delete_failed_alert, or its add_torrent_alert), and a readd whose add before waits
// for a rename (file_renamed_alert, not a critical alert: dropped when the queue is full). Such an alert may be lost
// (alerts_dropped_alert), so after m_leavingWatchMs without it, or at once after alerts_dropped_alert (now), what
// libtorrent says now decides. Nothing here deletes, moves or writes a file, and the next add goes to libtorrent only
// when no file of the earlier one is being deleted any more (see leavingStuck)
void Worker::watchLeaving(bool now)
{
    const qint64 at = m_clock.elapsed();
    QStringList ids;
    for (const auto &kv : m_leaving)
        if (!kv.second.empty() && (now || at - kv.second.front().waitSinceMs >= m_leavingWatchMs))
            ids << kv.first;
    for (const QString &id : std::as_const(ids))
        leavingStuck(id, now);
    ids.clear();
    for (const auto &kv : m_t)
        if (kv.second.readd && kv.second.renaming && (now || at - kv.second.waitSinceMs >= m_leavingWatchMs))
            ids << kv.first;
    for (const QString &id : std::as_const(ids))   // the rename's end may remove it from m_t (its removal follows)
        if (Torrent *t = find(id); t && t->readd && t->renaming)
            renameStuck(*t, now);
}

void Worker::leavingStuck(const QString &id, bool now)
{
    Torrent *f = leavingFront(id);
    if (!f || f->neverIn || f->behindProbe || !m_ses)   // a fetch of its file list leaves first: its own alerts
        return;
    if (!f->inSession) {   // its add_torrent_alert is awaited: removed at it (handleAlert)
        const QByteArray raw = QByteArray::fromHex(id.toLatin1());
        lt::torrent_handle h;
        if (raw.size() == int(lt::sha1_hash::size()))
            h = m_ses->find_torrent(lt::sha1_hash(raw.constData()));
        if (h.is_valid()) {   // libtorrent has it (its add alert was lost): out now, as at the alert
            qCWarning(lcBt) << "torrent" << id.left(8) << "an earlier add of it is in libtorrent without its add alert: removed now";
            f->h = h;
            f->inSession = true;
            f->waitSinceMs = m_clock.elapsed();
            if (f->quiet)
                f->h.replace_trackers({});
            const lt::remove_flags_t how = removeHow(*f);
            f->deleting = bool(how);
            m_ses->remove_torrent(f->h, how);
        } else if (!now) {   // libtorrent added nothing of it in all that time (its add failed, the alert lost)
            qCWarning(lcBt) << "torrent" << id.left(8) << "an earlier add of it never reached libtorrent:" << m_leavingWatchMs / 1000
                            << "s without its add alert, the next add goes on";
            leavingGone(id);
        }
        return;
    }
    // a torrent libtorrent has let go of entirely (the object is destroyed: its stop and its delete have run, each holds
    // it while it runs): gone, whatever alert of it was lost
    if (!f->h.is_valid() && !testDeleteRuns(id, *f)) {
        qCWarning(lcBt) << "torrent" << id.left(8) << "an earlier add of it has left libtorrent without its alerts, the next add goes on";
        leavingGone(id);
        return;
    }
    if (now)
        return;   // still there: its alerts may come yet
    // [readd-617] r4: still in libtorrent (a job of it has not ended: its stop, its delete, a write): the next add waits as
    // long as that takes, also when nothing of its files goes. Before, one whose files stayed went after the watch time:
    // its part file (.<id>.parts, the same name for every add of the id) could still be written by its end, over the new
    // add's (part_file.cpp flush_metadata_impl: its slot map, or the file deleted when that map is empty). Looked at again
    // each period, it goes on once libtorrent has let it go (the handle above)
    if (!std::exchange(f->waitLogged, true))
        qCWarning(lcBt) << "torrent" << id.left(8) << "an earlier add of it is still in libtorrent after" << m_leavingWatchMs / 1000
                        << "s: the next add waits for it";
    f->waitSinceMs = m_clock.elapsed();
}

// a readd waits for the rename of the add before (whose removal follows it): the file libtorrent is renaming may have
// lost its file_renamed_alert. libtorrent's own names say whether it is renamed (its mapping changes with the alert)
void Worker::renameStuck(Torrent &t, bool now)
{
    const std::shared_ptr<Torrent::Renaming> r = t.renaming;
    if (!r || r->inFlight < 0 || r->todo.empty() || r->todo.front().first != r->inFlight || !t.inSession || !t.ti
        || !t.h.is_valid())
        return;
    const int i = r->inFlight;
    std::string have;
    try {
        const lt::renamed_files renamed = t.h.get_renamed_files();
        const lt::filenames names(t.ti->layout(), renamed);
        have = names.file_path(lt::file_index_t(i));
    } catch (const std::exception &) {
        return;
    }
    if (cleanRel(QString::fromStdString(have)) == cleanRel(r->todo.front().second)) {
        qCWarning(lcBt) << "torrent" << t.id.left(8) << "a file renamed without its alert: the rename goes on";
        onFileRenamed(t.h, i, r->todo.front().second, nullptr);
        return;
    }
    if (!now && !std::exchange(t.waitLogged, true))   // libtorrent's job for it has not run yet: it waits on
        qCWarning(lcBt) << "torrent" << t.id.left(8) << "a rename waits for libtorrent for" << m_leavingWatchMs / 1000
                        << "s: the add of it since waits for it";
}

bool Worker::testSwallow(const char *kind)
{
#ifdef MX_TEST_HOOKS
    if (m_testSwallow.removeOne(QLatin1String(kind))) {
        ++m_testSwallowed;
        qCWarning(lcBt) << "test hook: an alert of libtorrent was taken away (MX_TEST_READD_SWALLOW)" << m_testSwallowed.load();
        return true;
    }
#else
    Q_UNUSED(kind)
#endif
    return false;
}

void Worker::lookAtLeavingNowForTests()
{
#ifdef MX_TEST_HOOKS
    watchLeaving(true);
#endif
}

void Worker::stateUpdateNowForTests(const QString &finishedId)
{
#ifdef MX_TEST_HOOKS
    if (!m_ses)
        return;
    const int before = m_testStateUpdates;
    for (int i = 0; i < 300; ++i) {
        m_ses->post_torrent_updates(kStatusFlags);
        m_ses->wait_for_alert(lt::milliseconds(100));
        drainAlerts();
        const Torrent *t = finishedId.isEmpty() ? nullptr : find(finishedId);
        if (m_testStateUpdates != before && (!t || t->finishedReported))
            return;
    }
#else
    Q_UNUSED(finishedId)
#endif
}

// [readd-617] at the end of the session: an add that still waits behind the removal of the one before (a rename, a drop)
// lived only in memory, and the record on the disk was the one before, marked to be removed after its rename: the next
// start restored the one removed and then removed it. Now the waiting add's record, .torrent and resume data take the
// place of the one before (as its add would have written them), and nothing of the one before is written any more. Its
// removal does not run (its files stay, also when they were to be deleted: nothing is lost); a rename or drop it cut
// leaves its files under the names they have now, and the add finds what is its own there
// [readd-617] r4: a readd that still waits at the end (its predecessor's rename or drop did not end in the end's wait) is
// not kept by BitTorrent, and nothing moves a file now: libtorrent's session still runs (a rename job of it may still
// come), and the step is the user's. The predecessor's record stays as it is, with its step's plan and its removal
// (Record::kAfterRemove, written when the removal began to wait): the next start finishes the step and runs the removal
// (restoreRecord: told to nobody), and the add comes again from where it was asked (the engine's row: it adds a torrent
// its row has and the backend has not); it waits for the predecessor as at run time (addTorrent). A crash at any moment
// leaves the same: this end is that case too
void Worker::persistWaitingReadds()
{
    for (auto &kv : m_t) {
        Torrent &old = kv.second;
        if (!old.readd || old.removing)
            continue;
        old.readd.reset();
        old.readdOps.clear();
        crashSeam(1);
        qCWarning(lcBt) << "torrent" << kv.first.left(8)
                        << "added again while its removal waited, at the end: the one before stays with what it was doing, the next start ends it and"
                           " removes it, then the add comes again";
    }
}

void Worker::crashSeam(int at)
{
#ifdef MX_TEST_HOOKS
    if (Q_UNLIKELY(qEnvironmentVariableIntValue("MX_TEST_READD_CRASH_AT") == at)) {
        qCWarning(lcBt) << "test hook: the process ends at re-add step" << at << "(MX_TEST_READD_CRASH_AT)";
        std::_Exit(3);
    }
#else
    Q_UNUSED(at)
#endif
}

namespace {
// [readd-617] r6 (review G1): an identity that can prove later that the file is the same and unchanged: one that proves
// (a birth time on POSIX, the file ID on Windows), with a change time, on a file system whose change time no program can
// set back (FileIdentity::ctimeTrusted: every write, truncation, rename or change of times moves it)
bool provesUnchanged(const mx::FileIdentity &f)
{
    return f.known && f.proves() && f.ctimeTrusted && f.changed != 0;
}
// the file there now is the one noted, unchanged since
bool sameUnchanged(const mx::FileIdentity &noted, const mx::FileIdentity &now)
{
    return noted.known && provesUnchanged(now) && noted.sameFile(now) && noted.size == now.size && noted.changed == now.changed;
}
} // namespace

// [readd-617] r5: <torrents>/<id>.leftnames (writeLeftNames)
QString Worker::leftNamesFile(const QString &id) const
{
    return torrentsDir(m_dataDir) + QLatin1Char('/') + id + QStringLiteral(".leftnames");
}

// [readd-617] r5 (review F1-F3): an add removed without its files while the id is added again, or at the start (told to
// nobody, kLeavingAtStart). The add of the id that follows comes from the engine's row, which never heard of a rename
// this add ran (the reports of a removed add go to nobody), and may come in a later session (a queued row adds its
// torrent when it is activated). So before the record goes, beside it: for each file whose name is not its own one or
// not the one it had before its last rename, where it is now (Record::names: what is on the disk) and the names an add
// may ask for it (its own one, Record::namesFrom). One note per id (written again over it), a few hundred bytes per such
// file. It goes with the next add of the id (used, or of another folder: rebaseNames, persistAdd), with any other removal
// of the id (deletePersisted), when a record of the id that is not leaving is restored (it was used and a stop came
// before it went: a second use cannot happen), and at the start for an id no row has (torrentsWithRows; after that the
// removal writes none for such an id). false: no note (nothing to note, or not written: the next add downloads what it misses)
// r6 (review G1): with the identity of the file at each name (mx::fileIdentityOf, taken now: the add is paused and its
// step on the disk has ended, nothing of it writes after this), or that there is none ("file": "none") or none that
// proves it ("unproven": no birth time, or a file system whose change time is not real: FAT, exFAT, network, FUSE): the
// add that follows takes a name only for the very file (rebaseNames)
bool Worker::writeLeftNames(const Torrent &t)
{
    if (!t.ti || !t.ti->is_valid())
        return false;
    const lt::file_storage &fs = t.ti->layout();
    const QString save = t.haveStatus && !t.st.save_path.empty() ? QString::fromStdString(t.st.save_path) : t.rec.savePath;
    QList<int> indexes = t.rec.names.keys();
    for (int i : t.rec.namesFrom.keys())
        if (!indexes.contains(i))
            indexes << i;
    QJsonObject files;
    for (int i : std::as_const(indexes)) {
        if (i < 0 || i >= fs.num_files())
            continue;
        const QString now = cleanRel(filePathOf(fs, t.rec.names, i));
        QJsonArray from;
        for (const QString &f : {cleanRel(QString::fromStdString(fs.file_path(lt::file_index_t(i)))), cleanRel(t.rec.namesFrom.value(i))})
            if (!f.isEmpty() && f != QLatin1String(".") && f != now && !from.contains(f))
                from.append(f);
        if (from.isEmpty())
            continue;
        QJsonObject entry{{QStringLiteral("now"), now}, {QStringLiteral("from"), from}};
        const mx::FileIdentity at = mx::fileIdentityOf(QDir(save).filePath(now));
        if (provesUnchanged(at))
            entry.insert(QStringLiteral("ident"), QJsonObject::fromVariantMap(at.toVariant()));
        else
            entry.insert(QStringLiteral("file"), at.known ? QStringLiteral("unproven") : QStringLiteral("none"));
        files.insert(QString::number(i), entry);
    }
    if (files.isEmpty())
        return false;
    const QJsonObject note{{QStringLiteral("savePath"), QDir::cleanPath(save)}, {QStringLiteral("files"), files}};
    if (!writeFileAtomic(leftNamesFile(t.id), QJsonDocument(note).toJson(QJsonDocument::Compact))) {
        qCWarning(lcBt) << "torrent" << t.id.left(8) << "the names its files are left under cannot be written: an add of it again downloads what it misses";
        return false;
    }
    return true;
}

// [readd-617] r4, r5: an add of an id that an add removed without its files left a note for (writeLeftNames), in the same
// folder: for each file it asks to be where that file was before (its own name, or the one before the rename of the one
// before), the name the file is under now. The files are found where they are, nothing is downloaded again and nothing
// stays under a name nobody tracks. A name of its own (given before the add) is kept. The engine is told the names after
// the add (Record::namesUntold). In another folder nothing is taken (the files there are not its own); the note goes with
// the add either way (persistAdd)
// r6 (review G1): the note is no proof that the file under a name is the torrent's: the user may have put a file of
// their own there since (or another download took the name), and the add would write into it, and a delete with files
// remove it. A name is taken only when the file there now is the one noted, unchanged: the same file (volume, inode or
// file ID, birth time: FileIdentity::sameFile, proves()), the same size and the same change time, on a file system whose
// change time no program can set back (ctimeTrusted). Elsewhere (FAT, exFAT, a network share, FUSE, no birth time) no
// name is taken. Nor a name two files would get, nor one that breaks the name rules (pathKeepsNameRules: a note is
// ours, but it is read from the disk). A name not taken: the file keeps the name the add asks for and downloads what it
// misses there (as without a note), and the file under the left name is not touched
void Worker::rebaseNames(Torrent &t, const AddRequest &req)
{
    if (m_recordsListed && !QFileInfo::exists(leftNamesFile(req.id)))
        return;
    const QJsonObject note = QJsonDocument::fromJson(readFile(leftNamesFile(req.id), 4 * 1024 * 1024)).object();
    if (note.isEmpty() || !req.atp->ti || !req.atp->ti->is_valid()
        || QDir::cleanPath(note.value(QStringLiteral("savePath")).toString()) != QDir::cleanPath(t.rec.savePath))
        return;
    const lt::file_storage &fs = req.atp->ti->layout();
    const QString save = QDir::cleanPath(t.rec.savePath);
    const QJsonObject files = note.value(QStringLiteral("files")).toObject();
    QMap<int, QString> take;   // index -> the name it takes
    int notTaken = 0;
    for (auto it = files.constBegin(); it != files.constEnd(); ++it) {
        bool ok = false;
        const int i = it.key().toInt(&ok);
        if (!ok || i < 0 || i >= fs.num_files())
            continue;
        const QJsonObject f = it.value().toObject();
        const QString now = cleanRel(f.value(QStringLiteral("now")).toString()), asked = cleanRel(filePathOf(fs, t.rec.names, i));
        if (now.isEmpty() || now == asked || !f.value(QStringLiteral("from")).toArray().contains(asked))
            continue;
        const QString own = cleanRel(QString::fromStdString(fs.file_path(lt::file_index_t(i))));
        const mx::FileIdentity noted = mx::FileIdentity::fromVariant(f.value(QStringLiteral("ident")).toObject().toVariantMap());
        if (!pathKeepsNameRules(now, {own, asked}) || !sameUnchanged(noted, mx::fileIdentityOf(QDir(save).filePath(now)))) {
            ++notTaken;
            continue;
        }
        take.insert(i, now);
    }
    // never two files under one name (with the names the others keep): such names are not taken, until none is left
    if (!take.isEmpty()) {
        const bool cs = names::caseSensitiveAt(save);
        for (bool again = true; again && !take.isEmpty();) {
            again = false;
            QHash<QString, int> uses;
            const auto pathOf = [&](int i) { return names::sameNameKey(take.contains(i) ? take.value(i) : cleanRel(filePathOf(fs, t.rec.names, i)), cs); };
            for (int i = 0; i < fs.num_files(); ++i)
                ++uses[pathOf(i)];
            for (auto it = take.begin(); it != take.end();) {
                if (uses.value(pathOf(it.key())) > 1) {
                    it = take.erase(it);
                    ++notTaken;
                    again = true;
                } else {
                    ++it;
                }
            }
        }
    }
    for (auto it = take.cbegin(); it != take.cend(); ++it) {
        if (it.value() == cleanRel(QString::fromStdString(fs.file_path(lt::file_index_t(it.key())))))
            t.rec.names.remove(it.key());
        else
            t.rec.names.insert(it.key(), it.value());
    }
    if (notTaken > 0)
        qCInfo(lcBt) << "torrent" << req.id.left(8) << notTaken
                     << "names the one before left files under are not taken: not the file it left there, unchanged, or a name of two files or against the name rules";
    if (!take.isEmpty()) {
        const int n = int(take.size());
        t.rec.namesUntold = true;   // written with the record (persistAdd)
        qCInfo(lcBt) << "torrent" << req.id.left(8) << "added again where the one before renamed" << n << "files: it takes their names";
    }
}

// [readd-617] r6: the names an add comes with (the engine's row: TorrentBackend::renameTorrentFiles before the add, where
// the facade cannot know the torrent's own paths yet) keep the name rules (pathKeepsNameRules, against its own paths): a
// name that does not is not taken (the file comes under its own name)
void Worker::keepNameRules(Torrent &t)
{
    if (!t.ti || !t.ti->is_valid() || t.rec.names.isEmpty())
        return;
    const lt::file_storage &fs = t.ti->layout();
    int refused = 0;
    for (auto it = t.rec.names.begin(); it != t.rec.names.end();) {
        if (it.key() < 0 || it.key() >= fs.num_files() || !pathKeepsNameRules(it.value(), {QString::fromStdString(fs.file_path(lt::file_index_t(it.key())))})) {
            it = t.rec.names.erase(it);
            ++refused;
        } else {
            ++it;
        }
    }
    if (refused > 0)
        qCWarning(lcBt) << "torrent" << t.id.left(8) << refused << "names asked for its files break the name rules: those files keep their own names";
}

// [readd-617] r5 (F5), r6 (review G3): the engine's row has these names now (Download::syncTorrentNames, after a
// snapshot that said namesUntold). Record::namesUntold goes only when they are the names of the record: each file the
// row names (or does not: its own path) is where the record has it. Otherwise (the row did not follow: it was renaming,
// removing or completing, or names changed meanwhile) it stays, and the next snapshot asks again
void Worker::namesTaken(const QString &id, const QMap<int, QString> &names)
{
    Torrent *t = find(id);
    if (!t || !t->rec.namesUntold || t->removing || t->gen == kLeavingAtStart || !t->ti || !t->ti->is_valid())
        return;
    const lt::file_storage &fs = t->ti->layout();
    QSet<int> indexes(t->rec.names.keyBegin(), t->rec.names.keyEnd());
    for (auto it = names.cbegin(); it != names.cend(); ++it)
        indexes.insert(it.key());
    for (int i : std::as_const(indexes)) {
        if (i < 0 || i >= fs.num_files())
            return;
        const QString own = cleanRel(QString::fromStdString(fs.file_path(lt::file_index_t(i))));
        if (cleanRel(filePathOf(fs, t->rec.names, i)) != (names.contains(i) ? cleanRel(names.value(i)) : own))
            return;
    }
    t->rec.namesUntold = false;
    persistRecord(*t);
}

// [readd-617] r5: at the start, once the engine knows its rows (reconcileTorrents): a note of left names of an id no row
// has is of no use (no row adds that torrent again), it goes, and none is written for such an id after this. So there is
// at most one note per torrent a row has; rows that went while OctoMX did not run (a database put back, lost) take theirs
// at the next start. Without an engine (tests) notes go only by the other ways (writeLeftNames)
void Worker::torrentsWithRows(const QStringList &ids)
{
    m_rowIds = QSet<QString>(ids.cbegin(), ids.cend());
    m_rowsKnown = true;
    ++m_rowTellSeq;   // [ghost-618] the guard: a tell lets go what it names; judged once the tells settled (guardJudge)
    m_rowTellMs = m_clock.elapsed();
    guardJudge();
    streamRowsNamed();   // [ghost-618] r2
    const QDir d(torrentsDir(m_dataDir));
    int gone = 0;
    for (const QString &fn : d.entryList({QStringLiteral("*.leftnames")}, QDir::Files))
        if (!m_rowIds.contains(QFileInfo(fn).completeBaseName()) && QFile::remove(d.filePath(fn)))
            ++gone;
    if (gone > 0)
        qCInfo(lcBt) << gone << "notes of the names files were left under, of torrents no row has: removed";
}

// [readd-617] r5 (review F4): an add that is in libtorrent only to leave (restored at the start with its removal written
// down, or removed while a rename or a drop of it runs): it ends its step on the disk (a rename, the files of a drop put
// back) and goes, and nobody learns of it meanwhile: paused (no peer in or out, nothing uploaded, no tracker, DHT or LSD
// announce), and no tracker (a quiet removal's way, [i2p-1]), DHT, LSD or PEX should anything run it. Nothing runs it again
// (leavingOnly: the end of a rename, runAgain). A torrent running now is paused as the user's pause does (its trackers
// are told it stopped, unless the removal is quiet: told nothing)
void Worker::quietToLeave(Torrent &t, lt::add_torrent_params *atp)
{
    const lt::torrent_flags_t off = lt::torrent_flags::disable_dht | lt::torrent_flags::disable_lsd | lt::torrent_flags::disable_pex;
    const auto quiet = [off](lt::add_torrent_params &p) {
        p.flags = (p.flags | lt::torrent_flags::paused | off) & ~lt::torrent_flags::auto_managed;
        p.trackers.clear();
        p.tracker_tiers.clear();
        p.url_seeds.clear();
        p.dht_nodes.clear();
        p.peers.clear();
    };
    if (atp)
        quiet(*atp);
    if (t.later)   // not in libtorrent yet (behind a fetch of its file list): it comes as quiet
        quiet(*t.later);
    if (t.inSession) {   // also again (its add alert): the same
        if (t.rec.afterRename & Record::kAfterQuiet)
            t.h.replace_trackers({});
        t.h.unset_flags(lt::torrent_flags::auto_managed);
        t.h.set_flags(off);
        t.h.pause();
        forgetRuns(t);   // [btfix11-618]
    }
    t.leavingOnly = true;
}

// [readd-617] r3: what goes with a removal: its files when asked, the part file of one without a row ([seed-611] nothing of
// it stays), else nothing. The same for every way a removal reaches libtorrent (removeTorrent, at its add alert, the
// watchdog)
lt::remove_flags_t Worker::removeHow(const Torrent &t) const
{
    return t.deleteFiles ? lt::session::delete_files : t.rec.noRow ? lt::session::delete_partfile : lt::remove_flags_t{};
}

// [readd-617] r3: libtorrent's torrent_removed_alert. Each add of an id is its own torrent in libtorrent, with its own
// handle: an alert is taken only by the add whose handle it names (an earlier add the watchdog let go while libtorrent
// still held it says "removed" later, with its own handle). An add whose add alert has not come is not in libtorrent:
// no removed alert is its own (before, the removing branch took any handle: the add was erased and told early, and its
// add alert then dropped its delete; the drop's branch ended a swap early)
void Worker::onRemovedAlert(const QString &id, const lt::torrent_handle &h)
{
    if (Torrent *f = leavingFront(id); f && f->inSession && f->h == h) {   // an earlier add of the id (see m_leaving)
        f->removedSeen = true;
        if (!f->deleting || f->deletedSeen)
            leavingGone(id);
        return;
    }
    m_byHandle.erase(h);
    auto it = m_t.find(id);
    if (it == m_t.end())
        return;
    Torrent &t = it->second;
    if (t.swap.step == Torrent::Swap::Removing) {   // [frag-611] back at once (out of the session since the swap began)
        if (t.swap.removeAsked && t.h == h)
            swapRemoved(t);
        return;
    }
    // (inSession: no row: an add in flight has no handle of libtorrent yet, so the handle check already refuses it)
    if (!t.removing || !t.inSession || !(t.h == h))
        return;   // not this add's (an earlier add of the id that the watchdog let go before, leavingStuck)
    if (t.deleting && !t.deletedSeen) {
        t.removedSeen = true;   // [readd-617] its files are still being deleted: gone once they are
        leave(t);
        return;
    }
    // [iss-12] the empty folder of a names step it was in; a move of that step still queued in libtorrent may make it again
    // a moment later: looked at once more then (only an empty folder goes)
    if (const QString stage = t.stage; !stage.isEmpty() && t.naming > 0)
        QTimer::singleShot(3000, this, [stage] { QDir().rmdir(stage); });
    removeStage(t);
    tellRemoved(t);
    bookDrop(t.id);   // [i77-618]
    m_t.erase(it);
}

void Worker::onDeletedAlert(const QString &id, const lt::torrent_handle &h)
{
    if (Torrent *f = leavingFront(id); f && f->inSession && f->deleting && f->h == h) {
        f->deletedSeen = true;
        if (f->removedSeen)
            leavingGone(id);
    } else if (Torrent *t = find(id); t && t->removing && t->deleting && t->h == h) {
        // (r4: no inSession here: deleting is set only where remove_torrent is called for a torrent in the session, and
        // nothing takes a torrent being removed out of it)
        t->deletedSeen = true;
    }
}

// [readd-617] r3 tests: MX_TEST_READD_HOLD=removed,deleted holds back the first alert of each kind of an id the worker
// knows (a leaving front, or one of m_t), as a disk that hangs would; replayHeldForTests gives them to the worker then.
// r5: leave holds the removal of the first add that only leaves (quietToLeave) once its step is done
bool Worker::testHold(const char *kind, const QString &id, const lt::torrent_handle &h)
{
#ifdef MX_TEST_HOOKS
    if (!m_testHold.isEmpty() && (leavingFront(id) || find(id)) && m_testHold.removeOne(QLatin1String(kind))) {
        m_testHeld.push_back({QLatin1String(kind), id, h});
        ++m_testHeldCount;
        qCWarning(lcBt) << "test hook: an alert of libtorrent is held back (MX_TEST_READD_HOLD)" << m_testHeldCount.load();
        return true;
    }
#else
    Q_UNUSED(kind)
    Q_UNUSED(id)
    Q_UNUSED(h)
#endif
    return false;
}

// [readd-617] r4 tests: libtorrent's torrent object of a removal kept (MX_TEST_READD_KEEP), as a job of it that never ends
// would keep it: its handle stays valid. Let go on libtorrent's own thread (replayHeldForTests, the end)
void Worker::testKeep(const lt::torrent_handle &h)
{
#ifdef MX_TEST_HOOKS
    if (m_testKeep)
        if (auto p = h.native_handle())
            m_testKept.push_back(std::move(p));
#else
    Q_UNUSED(h)
#endif
}

void Worker::testLetKeptGo()
{
    if (m_testKept.empty() || !m_ses)
        return;
    boost::asio::post(m_ses->get_context(), [kept = std::exchange(m_testKept, {})]() mutable { kept.clear(); });
}

void Worker::replayHeldForTests(int n)
{
#ifdef MX_TEST_HOOKS
    testLetKeptGo();
    std::vector<HeldAlert> held;
    if (n < 0 || n >= int(m_testHeld.size())) {
        held = std::exchange(m_testHeld, {});
    } else {
        held.assign(m_testHeld.begin(), m_testHeld.begin() + n);
        m_testHeld.erase(m_testHeld.begin(), m_testHeld.begin() + n);
    }
    for (const HeldAlert &x : held) {
        if (x.kind == QLatin1String("removed")) {
            onRemovedAlert(x.id, x.h);
        } else if (x.kind == QLatin1String("leave")) {   // [readd-617] r5: the removal of one that only leaves
            if (const Torrent *t = find(x.id))
                removeTorrent(x.id, t->rec.afterRename & Record::kAfterDeleteFiles, t->rec.afterRename & Record::kAfterQuiet);
        } else {
            onDeletedAlert(x.id, x.h);
        }
    }
#endif
}

void Worker::lookAsAtWatchTimeForTests()
{
#ifdef MX_TEST_HOOKS
    QStringList ids;
    for (const auto &kv : m_leaving)
        if (!kv.second.empty())
            ids << kv.first;
    for (const QString &id : std::as_const(ids))
        leavingStuck(id, false);
#endif
}

void Worker::everyTorrentForTests()
{
#ifdef MX_TEST_HOOKS
    Config c = m_cfg;
    c.maxConnectionsPerTorrent += 1;
    c.maxUploadsPerTorrent += 1;
    c.pex = !c.pex;
    applyConfig(c);
    setUserNodes(m_userNodes, m_userTrackers + QStringList{QStringLiteral("http://127.0.0.1:9/announce")});
#endif
}

int Worker::watchedForTests(const QString &id)
{
    const Torrent *t = find(id);
    return t ? int(t->watch.size()) : -1;
}

// [readd-617] r3 tests: a deleted alert held back (MX_TEST_READD_HOLD) is a delete that runs
bool Worker::testDeleteRuns(const QString &id, const Torrent &f) const
{
#ifdef MX_TEST_HOOKS
    for (const HeldAlert &x : m_testHeld)
        if (x.kind == QLatin1String("deleted") && x.id == id && f.deleting)
            return true;
#else
    Q_UNUSED(id)
    Q_UNUSED(f)
#endif
    return false;
}

bool Worker::frontGoneForTests(const QString &id)
{
    const auto it = m_leaving.find(id);
    return it != m_leaving.end() && !it->second.empty() && it->second.front().inSession && !it->second.front().h.is_valid();
}

int Worker::swapStepForTests(const QString &id)
{
    const Torrent *t = find(id);
    return t ? int(t->swap.step) : -1;
}

bool Worker::rowlessForTests(const QString &id)
{
    const Torrent *t = find(id);
    return t && t->rec.noRow;
}

bool Worker::quietForTests(const QString &id, bool noTrackers)
{
    Torrent *t = find(id);
    if (!t || !t->inSession || !t->leavingOnly)
        return false;
    const lt::torrent_status st = t->h.status({});
    const lt::torrent_flags_t off = lt::torrent_flags::disable_dht | lt::torrent_flags::disable_lsd | lt::torrent_flags::disable_pex;
    return (st.flags & lt::torrent_flags::paused) && !(st.flags & lt::torrent_flags::auto_managed) && (st.flags & off) == off
           && (!noTrackers || t->h.trackers().empty());
}

bool Worker::knownForTests(const QString &id)
{
    return find(id) != nullptr;
}

void Worker::leaveNotesForTests(const QString &id)
{
    Torrent *t = find(id);
    for (int i = 0; t && t->inSession && i < 3; ++i) {
        holdUnsure(*t, true);
        t->unsureRan = t->unsureAuto = true;
        holdUnsure(*t, false);
        runBack(*t, 2, "a test");
        runBack(*t, 1, "a test");
        setAutoManaged(*t, "a test");
    }
}

bool Worker::runsForTests(const QString &id)
{
    const Torrent *t = find(id);
    return t && t->inSession && !t->removing && t->h.is_valid() && !(t->h.flags() & lt::torrent_flags::paused);
}

bool Worker::shownForTests(const QString &id)
{
    const Torrent *t = find(id);
    return t && t->gen != kLeavingAtStart;
}

void Worker::runForTests(const QString &id, const std::vector<std::function<void()>> &ops, bool asNotRemoving)
{
#ifdef MX_TEST_HOOKS
    for (const auto &op : ops) {
        Torrent *t = find(id);
        const bool was = t && t->removing;
        if (t && asNotRemoving)
            t->removing = false;
        forAdd(id, t ? t->gen : 0, op);
        if (Torrent *x = find(id); x && asNotRemoving)
            x->removing = was;
    }
#else
    Q_UNUSED(id)
    Q_UNUSED(ops)
    Q_UNUSED(asNotRemoving)
#endif
}

bool Worker::handleGoneForTests(const QString &id)
{
    const Torrent *t = find(id);
    return t && t->inSession && !t->h.is_valid();
}

// [readd-617] r3: a step that the removal of an add with a re-add waits for (a rename, a drop: removeTorrent defers it)
bool Worker::readdStepRuns(const Torrent &t) const
{
    return t.readd && (t.renaming || t.renamePending || t.swap.step != Torrent::Swap::None);
}

// [readd-617] r3: at the end, the renames and drops that re-adds wait for are given the time left of the end's wait
// (spent on the resume data first): libtorrent's alerts are taken until they end, and the removal and the re-add follow
// as in the session (the re-add's record is then written by its add). What is left after it is cut
// (persistWaitingReadds)
void Worker::waitForReaddSteps(qint64 untilMs, const QElapsedTimer &clock)
{
    auto running = [this] {
        int n = 0;
        for (const auto &kv : m_t)
            n += readdStepRuns(kv.second) ? 1 : 0;
        return n;
    };
    if (!m_ses || running() == 0)
        return;
    while (running() > 0 && clock.elapsed() < untilMs) {
        m_ses->wait_for_alert(lt::milliseconds(qBound(qint64(1), untilMs - clock.elapsed(), qint64(100))));
        drainAlerts();
        watchLeaving(true);   // a rename whose alert is lost
    }
    if (const int left = running(); left > 0)
        qCWarning(lcBt) << "end:" << left << "renames or drops that re-adds wait for did not end in" << untilMs << "ms: they are cut";
}

void Worker::postSnapshots(const QList<TorrentSnapshot> &snaps, const QList<quint64> &gens)
{
    post([sink = m_sink, snaps, gens] {
        QList<TorrentSnapshot> now;
        now.reserve(snaps.size());
        for (int i = 0; i < snaps.size(); ++i)
            if (sink->wCurrent(snaps.at(i).id, gens.value(i)))
                now.append(snaps.at(i));
        if (!now.isEmpty())
            sink->wSnapshots(now);
    });
}

// [btaway-618] the disk paths of up to `max` files that hold data on record (the pieces the resume data has, then those
// begun): whether its files are there
QStringList Worker::claimedFiles(const lt::add_torrent_params &atp, int max, const lt::typed_bitfield<lt::piece_index_t> *have)
{
    const lt::typed_bitfield<lt::piece_index_t> &claimed = have && have->size() > 0 ? *have : atp.have_pieces;   // [btaway-618] round 8
    QStringList out;
    if (!atp.ti || !atp.ti->is_valid())
        return out;
    const lt::file_storage &fs = atp.ti->layout();
    std::set<int> seen;
    const auto take = [&](lt::piece_index_t p) {
        if (static_cast<int>(p) < 0 || static_cast<int>(p) >= fs.num_pieces())
            return;
        for (const lt::file_slice &sl : fs.map_block(p, 0, fs.piece_size(p))) {
            const int f = static_cast<int>(sl.file_index);
            if (sl.size <= 0 || fs.pad_file_at(sl.file_index) || !seen.insert(f).second || int(out.size()) >= max)
                continue;
            const auto rn = atp.renamed_files.find(sl.file_index);
            out << (rn != atp.renamed_files.end()
                        ? QDir::cleanPath(QDir(QString::fromStdString(atp.save_path)).filePath(QDir::fromNativeSeparators(QString::fromStdString(rn->second))))
                        : QDir::cleanPath(QDir::fromNativeSeparators(QString::fromStdString(fs.file_path(sl.file_index, atp.save_path)))));
        }
    };
    for (int p = 0; p < claimed.size() && int(out.size()) < max; ++p)
        if (claimed.get_bit(lt::piece_index_t(p)))
            take(lt::piece_index_t(p));
    for (const auto &u : atp.unfinished_pieces) {
        if (int(out.size()) >= max)
            break;
        take(u.first);
    }
    return out;
}

// [btaway-618] round 8: nothing on record: no piece its resume data had (claimedHave, before a full check asked for
// forgets them), none now, no block of a piece begun
bool Worker::nothingOnRecord(const Torrent &t, const lt::add_torrent_params &atp)
{
    return t.claimedHave.count() == 0 && atp.have_pieces.count() == 0 && atp.unfinished_pieces.empty();
}

// [btaway-618] round 8: the disk paths of up to `max` files it wants (a torrent with nothing on record: whether a file
// sits at one of its names)
QStringList Worker::wantedFiles(const lt::add_torrent_params &atp, int max)
{
    QStringList out;
    if (!atp.ti || !atp.ti->is_valid())
        return out;
    const lt::file_storage &fs = atp.ti->layout();
    for (int i = 0; i < fs.num_files() && int(out.size()) < max; ++i) {
        const lt::file_index_t fi(i);
        if (fs.pad_file_at(fi) || fs.file_size(fi) <= 0
            || (std::size_t(i) < atp.file_priorities.size() && atp.file_priorities[std::size_t(i)] == lt::dont_download))
            continue;
        const auto rn = atp.renamed_files.find(fi);
        out << (rn != atp.renamed_files.end()
                    ? QDir::cleanPath(QDir(QString::fromStdString(atp.save_path)).filePath(QDir::fromNativeSeparators(QString::fromStdString(rn->second))))
                    : QDir::cleanPath(QDir::fromNativeSeparators(QString::fromStdString(fs.file_path(fi, atp.save_path)))));
    }
    return out;
}

// [btaway-618] round 6 (the stricter rule): a folder whose noted drive is away holds its downloads also when files are
// there at that path on another drive (the mount point's own folder on the system disk, a copy of them): no second copy
// that goes its own way is made there. Round 8 (the review of round 7): only the noted drive itself releases it: the same
// place and the same identity (mx::compareIdentities: Same). Every other answer (Different: another drive, or the same
// one that Windows named anew on another computer or after a reinstall; CannotTell: an identity of another kind or none
// read now; another root: a drive mounted over the place, or the one below it) holds it: with files at its names their
// pieces are read first (HeldFolder::prove, proveHeld): proven its data, it is released and the drive noted as read now;
// with none it waits. A record without a noted drive (6.17), or one noted without an identity (a network share, a note
// of before 6.11), is told by its place alone, as before
bool Worker::mayRelease(const QString &noted, const HeldFolder &h)
{
    if (noted.trimmed().isEmpty() || mx::volumeIdentityOf(noted).isEmpty())
        return !mx::notedDriveGone(noted, h.root);
    return !h.root.isEmpty() && mx::normalizedRoot(noted) == mx::normalizedRoot(h.root)
           && mx::compareIdentities(noted, h.root) == mx::IdentityMatch::Same;
}

// [btaway-618] round 8 (the review of round 7): a held torrent with files at its names in its folder, on a drive that is
// not proven the noted one (mayRelease): those files are its data only if every piece its resume data said it had
// (Torrent::claimedHave) hashes right again from them, and it had one at least. Somebody else's files at the same names
// (another stick at the same letter with the same folders) fail at their first piece. Nothing is added, written, renamed
// or made before the answer; the row says "Waiting for its folder" meanwhile. Proven: the drive is noted as read now and
// it is added (the pieces just read are not read again). Not proven: it stays held, and is not read again in this
// session unless the drive read at its folder changes (m_proofFailed). One torrent at a time, on a thread of its own
// [btaway-618] r8b review (M1): what is at `path` now, as a text two looks compare: nothing, a link (and where to), not a
// plain file, or a plain file by its identity (volume, inode or file id, birth time), size, change and modification times
QString Worker::pinOf(const QString &path)
{
    const QFileInfo fi(path);
    if (fi.isSymLink())
        return QStringLiteral("link:") + fi.symLinkTarget();
    if (!fi.exists())
        return QStringLiteral("absent");
    if (!fi.isFile())
        return QStringLiteral("other");
    const mx::FileIdentity id = mx::fileIdentityOf(path);
    return QStringLiteral("file:%1:%2:%3:%4:%5:%6:%7")
        .arg(id.known ? 1 : 0)
        .arg(id.volume)
        .arg(QString::fromLatin1(id.id.toHex()))
        .arg(id.birth)
        .arg(id.changed)
        .arg(fi.size())
        .arg(fi.lastModified().toMSecsSinceEpoch());
}

void Worker::queueProof(const Torrent &t, const QString &root)
{
    if (root.isEmpty() || t.holdForGood || t.taking || m_proofs.contains(t.id) || m_proofQueue.contains(t.id))
        return;
    if (const auto f = m_proofFailed.constFind(t.id); f != m_proofFailed.cend() && f.value() == root)
        return;
    m_proofQueue.append(t.id);   // started at the next tick (lookHeldFolders): at a start the torrent is not held yet
    postHeld(t);
}

// [btaway-618] round 8: a held torrent whose folder is there: its files waiting to be read or being read (folderProving),
// or read and not proven its own (folderNotProven): its row's tip says so, not "is not there now"
void Worker::heldFlags(const Torrent &t, TorrentSnapshot &s) const
{
    if (t.folderWait.isEmpty())
        return;
    s.folderProving = m_proofQueue.contains(t.id) || m_proofs.contains(t.id);
    s.folderNotProven = !s.folderProving && m_proofFailed.contains(t.id);
}

void Worker::postHeld(const Torrent &t)
{
    if (t.inSession || !t.later || t.folderWait.isEmpty() || t.gen == kLeavingAtStart)
        return;   // at a start before its first snapshot: that one carries the flags (restoreRecord)
    TorrentSnapshot s = snapshotFromParams(*t.later, t.rec);
    s.folderWaiting = t.folderWait;
    s.takePending = t.taking;
    if (t.rec.dataDriveOf == t.folderWait)
        s.folderDrive = t.rec.dataDrive;
    heldFlags(t, s);
    postFor(t, [sink = m_sink, snaps = QList<TorrentSnapshot>{s}] { sink->wSnapshots(snaps); });
}

void Worker::proveHeld()
{
    for (auto it = m_proofs.begin(); it != m_proofs.end();) {
        const std::shared_ptr<PieceProof> pr = it.value();
        if (!pr->done.load()) {
            // [btaway-618] round 8c (the reviewer's look): one cancelled (its torrent removed) that does not answer within
            // 10 s (a read blocked on a dying disk) stops counting: left behind as at the end (it holds no `this`), so the
            // other held torrents' proofs go on. Its place in the hashing gate was given back by the cancel (HashGate::cancel)
            if (pr->cancel.load() && pr->cancelMs >= 0 && m_clock.elapsed() - pr->cancelMs > 10000) {
                const QString id = it.key();
                qCWarning(lcBt) << "torrent" << id.left(8) << "a read of its files did not stop within 10 s after it was removed (a disk that does not answer): it is left behind";
                if (m_proofThread.joinable())
                    m_proofThread.detach();
                it = m_proofs.erase(it);
                continue;
            }
            ++it;
            continue;
        }
        const QString id = it.key();
        it = m_proofs.erase(it);
        if (m_proofThread.joinable())
            m_proofThread.join();   // its answer is in: the thread ends now
        Torrent *t = find(id);
        if (!t || !t->later || t->removing || t->folderWait != pr->folder || t->holdForGood)
            continue;
        std::lock_guard<std::mutex> l(pr->mutex);
        if (pr->answer != PieceProof::Answer::Proven && pr->answer != PieceProof::Answer::Changed) {
            m_proofFailed.insert(id, pr->root);
            switch (pr->answer) {
            case PieceProof::Answer::Wrong:
                qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "the files at its names in" << userText(QDir::toNativeSeparators(pr->folder)) << "are not its data (piece" << pr->wrong
                                          << "does not hash right;" << pr->checked << "of" << pr->claimed << "did): it waits for its drive, nothing is written there";
                break;
            case PieceProof::Answer::Unreadable:
                qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "the files at its names in" << userText(QDir::toNativeSeparators(pr->folder)) << "cannot all be read, or are shorter than its pieces"
                                          << "(" << pr->checked << "of" << pr->claimed << "pieces hash right): it waits for its drive, nothing is written there";
                break;
            case PieceProof::Answer::NoPieces:
                qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "files are at its names in" << userText(QDir::toNativeSeparators(pr->folder)) << "and none of them holds"
                                          << "a piece of it with a byte that is not zero: it waits for its drive, nothing is written there";
                break;
            case PieceProof::Answer::NoV1:
                qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "files are at its names in" << userText(QDir::toNativeSeparators(pr->folder)) << "and its pieces cannot be checked here (a v2 torrent):"
                                          << "it waits for its drive, nothing is written there";
                break;
            case PieceProof::Answer::DriveChanged:
                qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "the drive at" << userText(QDir::toNativeSeparators(pr->folder)) << "changed while its files were read: read again later";
                m_proofFailed.remove(id);
                break;
            case PieceProof::Answer::Stopped:   // cancelled (removed, the program ends): not decided, read again later
                m_proofFailed.remove(id);
                break;
            case PieceProof::Answer::Proven:
            case PieceProof::Answer::Changed:   // (below)
                break;
            }
            postHeld(*t);
            continue;
        }
        // [btaway-618] r8b review (M1): the files are not pinned while the proof waits for its answer to be taken (and it
        // may wait long in the hashing queue before): every wanted name is looked at again here, just before the release.
        // Anything changed since the read (another file, written, a file where there was none, one gone): read again.
        // Three proofs in a row that changed under it: it stays held ("could not confirm"), read again on Verify File
        int changedAt = -1;
        if (pr->answer == PieceProof::Answer::Changed)
            changedAt = std::max(0, pr->changedAt);   // changed during the read (round 8c)
        else if (pr->answer == PieceProof::Answer::Proven)
            for (const auto &kv : pr->pins)
                if (pinOf(kv.second.first) != kv.second.second) {
                    changedAt = kv.first;
                    break;
                }
        if (changedAt >= 0) {
            const int rounds = ++m_proofChanged[id];
            if (rounds >= 3) {
                m_proofChanged.remove(id);
                m_proofFailed.insert(id, pr->root);
                qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "the files in" << userText(QDir::toNativeSeparators(pr->folder)) << "changed after they were read, three times"
                                          << "(file" << changedAt << "): it waits for its drive, nothing is written there";
            } else if (pr->answer == PieceProof::Answer::Changed) {
                qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "file" << changedAt << "in" << userText(QDir::toNativeSeparators(pr->folder))
                                       << "changed while the files were read: they are read again";
                m_proofQueue.append(id);
            } else {
                qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "file" << changedAt << "in" << userText(QDir::toNativeSeparators(pr->folder))
                                       << "changed after the files were read: they are read again";
                m_proofQueue.append(id);
            }
            postHeld(*t);
            continue;
        }
        m_proofChanged.remove(id);
        m_proofFailed.remove(id);
        lt::add_torrent_params &atp = *t->later;
        for (int i : std::as_const(pr->unproven)) {   // proved nothing: never written into (see the proof)
            const QString to = freeNameBeside(*t, atp, i);
            qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "file" << i << "sits at its name and proved nothing (no piece of it with a byte that is not"
                                      << "zero hashes right, or it is longer): it is not touched, the torrent's file is" << userText(QFileInfo(to).fileName());
        }
        // (c) the pieces it claimed that touch a file sent to a free name: the new file has none of their bytes
        for (int p : std::as_const(pr->dropPieces)) {
            if (p < atp.have_pieces.size())
                atp.have_pieces.clear_bit(lt::piece_index_t(p));
            if (p < atp.verified_pieces.size())
                atp.verified_pieces.clear_bit(lt::piece_index_t(p));
            atp.unfinished_pieces.erase(lt::piece_index_t(p));
            if (p < t->claimedHave.size())
                t->claimedHave.clear_bit(lt::piece_index_t(p));
        }
        if (!pr->dropPieces.isEmpty())
            atp.flags &= ~lt::torrent_flags::seed_mode;
        if (pr->claimed == 0)   // (2) without claims: what the files hold is counted by libtorrent (as without resume data)
            checkInFullNow(*t, atp);
        t->rec.dataDrive = pr->root;
        t->rec.dataDriveOf = pr->folder;
        persistRecord(*t);
        qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "the files in" << userText(QDir::toNativeSeparators(pr->folder)) << "are its own (" << pr->ownFiles
                               << "files;" << pr->checked << "pieces on record hash right): the drive is noted as read now; it is added";
        checkOriginsAtStart(*t, atp.save_path);   // [btfix11-618] as below: its folder was not there at the start
        t->folderWait.clear();
        QTimer::singleShot(0, this, [this, id] { releaseTorrent(id); });
    }
    if (!m_proofs.isEmpty())
        return;   // one at a time
    while (!m_proofQueue.isEmpty()) {
        const QString id = m_proofQueue.takeFirst();
        Torrent *t = find(id);
        if (!t || !t->later || t->removing || t->folderWait.isEmpty() || t->holdForGood || t->taking || m_judges.contains(id)
            || !t->later->ti || !t->later->ti->is_valid())
            continue;
        const lt::add_torrent_params &atp = *t->later;
        const std::shared_ptr<const lt::torrent_info> ti = atp.ti;
        const lt::file_storage &fs = ti->layout();
        const std::string save = t->folderWait.toStdString();
        QHash<int, QString> paths;
        for (int i = 0; i < fs.num_files(); ++i) {
            const auto r = atp.renamed_files.find(lt::file_index_t(i));
            paths.insert(i, r != atp.renamed_files.end()
                                ? QDir::cleanPath(QDir(t->folderWait).filePath(QDir::fromNativeSeparators(QString::fromStdString(r->second))))
                                : QDir::cleanPath(QDir::fromNativeSeparators(QString::fromStdString(fs.file_path(lt::file_index_t(i), save)))));
        }
        const lt::typed_bitfield<lt::piece_index_t> have = t->claimedHave.size() > 0 ? t->claimedHave : atp.have_pieces;
        QSet<int> wanted;   // the files it wants (a file sitting at the name of one it does not want: freeNamesForUnwanted)
        for (int i = 0; i < fs.num_files(); ++i)
            if (!(std::size_t(i) < atp.file_priorities.size() && atp.file_priorities[std::size_t(i)] == lt::dont_download))
                wanted.insert(i);
        auto pr = std::make_shared<PieceProof>();
        pr->folder = t->folderWait;
        pr->job = std::make_shared<HashGate::Job>(false);
        // the shares of files it does not want, or not at their names, are in libtorrent's part file (as libtorrent reads them)
        const QString partFile = QDir(t->folderWait).filePath(QLatin1Char('.') + id + QStringLiteral(".parts"));
        qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "files are at its names in" << userText(QDir::toNativeSeparators(pr->folder))
                               << "on a drive not proven its own: they are read before anything else (" << have.count() << "pieces on record)";
        const std::shared_ptr<HashGate> gate = m_gate;
        // [btaway-618] r8b review: test seams (MX_TEST_HOOKS builds; tst_bt_drop): the drive read at the end of the read
        // (MX_TEST_PROOF_END_ROOT: "the drive changed during the read"); after the read, a file made (MX_TEST_PROOF_READ_MARK)
        // and a wait before the answer (MX_TEST_PROOF_HOLD_MS: "a file replaced after the read")
        QString hookEndRoot, hookMark;
        int hookHoldMs = 0, hookMidPiece = -1;
#ifdef MX_TEST_HOOKS
        hookEndRoot = qEnvironmentVariable("MX_TEST_PROOF_END_ROOT");
        hookMark = qEnvironmentVariable("MX_TEST_PROOF_READ_MARK");
        hookHoldMs = qEnvironmentVariableIntValue("MX_TEST_PROOF_HOLD_MS");
        // (MX_TEST_PROOF_MID_PIECE: the mark and the wait come right after that piece was read, in the middle of the read)
        // (MX_TEST_PROOF_BEFORE_END: after the look at every file, before the names are compared at the end of the read)
        if (qEnvironmentVariableIsSet("MX_TEST_PROOF_MID_PIECE"))
            hookMidPiece = qEnvironmentVariableIntValue("MX_TEST_PROOF_MID_PIECE");
        else if (qEnvironmentVariableIsSet("MX_TEST_PROOF_BEFORE_END"))
            hookMidPiece = -2;
#endif
        // (no `this`: a thread blocked on a dying disk is left behind at the end, cancelProof)
        const auto work = [pr, ti, paths, have, wanted, gate, partFile, hookEndRoot, hookMark, hookHoldMs, hookMidPiece] {
            // [btaway-618] round 8 (M3): the one reader's place, in the gate's queue as an ordinary job between two files of
            // the library (one file at a time by default), at the lowest priority, paced after each piece (the user's
            // limit, the downloads, the disk). It waits with the user's pause of the hashing (the gate does not tell a
            // background job of a download from the library's). Cancelled per piece (pr->cancel: removed, the end)
            mx::background::lowerThread(mx::background::Level::Idle);
            const HashGate::Job &job = *pr->job;
            const auto turn = qScopeGuard([gate, &job] { if (gate) gate->fileDone(job); });
            const QString root = mx::storageRootOf(pr->folder + QStringLiteral("/."));
            const lt::file_storage &files = ti->layout();
            PieceProof::Answer answer = PieceProof::Answer::Proven;
            int checked = 0, wrong = -1;
            const int claimed = have.count();
            std::map<int, std::unique_ptr<QFile>> open;
            int onFile = -1;
            QElapsedTimer clock;
            // the bytes of piece p as the files hold them (pad files: zeros; a file not wanted or not at its name: its
            // share in the part file); false: a share cannot be read whole. *right: it hashes right; nonZero: the files
            // with a byte that is not zero in their share
            // share: per file, its bytes in this piece and whether one of them is not zero
            using Share = std::map<int, std::pair<qint64, bool>>;
            const auto hashPiece = [&](int p, bool *right, Share *share) {
                const std::vector<lt::file_slice> slices = files.map_block(lt::piece_index_t(p), 0, files.piece_size(lt::piece_index_t(p)));
                // M1: the files below the first one of this piece are done with (pieces are read in order): closed
                const int first = slices.empty() ? 0 : static_cast<int>(slices.front().file_index);
                for (auto f = open.begin(); f != open.end() && f->first < first;)
                    f = open.erase(f);
                lt::hasher h;
                qint64 inPiece = 0;
                for (const lt::file_slice &sl : slices) {
                    QByteArray b;
                    const int k = static_cast<int>(sl.file_index);
                    const qint64 at = inPiece;
                    inPiece += sl.size;
                    if (files.pad_file_at(sl.file_index)) {
                        b = QByteArray(int(sl.size), '\0');
                    } else {
                        const QFileInfo fi(paths.value(k));
                        const bool atName = fi.isFile() && !fi.isSymLink();
                        if (!wanted.contains(k) || !atName)   // M2: as libtorrent and leftoverIsOwn read it
                            b = partFileBytes(partFile, *ti, lt::piece_index_t(p), at, sl.size);
                        if (b.size() != sl.size && wanted.contains(k) && atName) {
                            auto &f = open[k];
                            if (!f) {
                                f = std::make_unique<QFile>(paths.value(k));
                                if (!f->open(QIODevice::ReadOnly))
                                    f->close();
                            }
                            if (f->isOpen() && f->seek(sl.offset))
                                b = f->read(sl.size);
                        }
                    }
                    if (b.size() != sl.size)
                        return false;
                    if (share && !files.pad_file_at(sl.file_index)) {
                        auto &sh = (*share)[k];
                        sh.first += sl.size;
                        sh.second = sh.second || b.count('\0') != b.size();
                    }
                    h.update(lt::span<char const>(b.constData(), b.size()));
                }
                *right = h.final() == ti->hash_for_piece(lt::piece_index_t(p));
                return true;
            };
            // the gate before a piece (its turn, its place, the pause); false: cancelled
            const auto before = [&](int p) {
                if (pr->cancel.load())
                    return false;
                if (gate) {
                    const int first = static_cast<int>(files.map_block(lt::piece_index_t(p), 0, 1).front().file_index);
                    if (first != onFile) {
                        onFile = first;
                        gate->onFile(job, paths.value(first));
                    }
                    if (gate->mustWait(job)) {
                        open.clear();   // nothing open while it stands still
                        if (!gate->wait(job) || pr->cancel.load())
                            return false;
                    }
                }
                clock.start();
                return true;
            };
            const auto hookWait = [&] {   // the test seam's mark and wait (MX_TEST_HOOKS builds only set them)
                if (!hookMark.isEmpty()) {
                    QFile mark(hookMark);
                    if (mark.open(QIODevice::WriteOnly | QIODevice::Append))
                        mark.write("read\n");
                }
                for (int w = 0; w < hookHoldMs && !pr->cancel.load(); w += 50)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
            };
            const auto after = [&](int p) {
                if (p == hookMidPiece)
                    hookWait();
                const qint64 us = clock.isValid() ? clock.nsecsElapsed() / 1000 : 0;
                return !pr->cancel.load() && (!gate || gate->pace(job, files.piece_size(lt::piece_index_t(p)), us, us));
            };
            // [btaway-618] r8b review, rule (b): per file, its bytes that lie in pieces that hashed right, and whether one of
            // them is not zero. A file is proven its own when those bytes add up to min(its size, a piece length) and are
            // not all zero: a few header bytes in a neighbour's boundary piece prove nothing
            std::map<int, std::pair<qint64, bool>> rightOf;
            std::set<int> hashedRight, hashedWrong;
            const auto countRight = [&](int p, const Share &sh) {
                if (!hashedRight.insert(p).second)
                    return;
                for (const auto &kv : sh) {
                    auto &r = rightOf[kv.first];
                    r.first += kv.second.first;
                    r.second = r.second || kv.second.second;
                }
            };
            const auto provenByRight = [&](int i) {
                const auto it = rightOf.find(i);
                const qint64 need = std::min<qint64>(files.file_size(lt::file_index_t(i)), files.piece_length());
                return it != rightOf.end() && it->second.second && it->second.first >= need;
            };
            // [btaway-618] round 8c (the reviewer's look at add86a75): every wanted name as it is BEFORE anything is read. The
            // read may take hours (the hashing queue, the user's pause): a file replaced after its pieces were read, or one
            // that appears at a name during the read (counted proven by bytes read while it was not there), differs at the
            // end of the read (that round does not count: read again) or at the release (proveHeld); reading changes no size
            // or time, so these pins are the ones compared at the release
            std::map<int, std::pair<QString, QString>> pins;
            {
                QList<int> all(wanted.cbegin(), wanted.cend());
                std::sort(all.begin(), all.end());
                for (int i : std::as_const(all))
                    if (!files.pad_file_at(lt::file_index_t(i)))
                        pins[i] = {paths.value(i), pinOf(paths.value(i))};
            }
            int changedInRead = -1;
            if (!ti->info_hashes().has_v1()) {
                answer = PieceProof::Answer::NoV1;
            } else {
                // (1) with claims: every piece its resume data said it had must hash right again
                for (int p = 0; p < have.size() && answer == PieceProof::Answer::Proven; ++p) {
                    if (!have.get_bit(lt::piece_index_t(p)))
                        continue;
                    if (!before(p)) {
                        answer = PieceProof::Answer::Stopped;
                        break;
                    }
                    bool right = false;
                    Share sh;
                    if (!hashPiece(p, &right, &sh)) {
                        answer = PieceProof::Answer::Unreadable;
                        break;
                    }
                    if (!right) {
                        answer = PieceProof::Answer::Wrong;
                        wrong = p;
                        break;
                    }
                    ++checked;
                    countRight(p, sh);
                    if (!after(p)) {
                        answer = PieceProof::Answer::Stopped;
                        break;
                    }
                }
            }
            // [btaway-618] round 8 (the review of the fix, H2), ONE judgement per file for both forms. A file wanted that
            // sits at its name (a link, anything that is not a plain file, or a plain file with bytes) is the torrent's own
            // only when its bytes that lie in pieces that hash right add up to min(its size, a piece length) and are not
            // all zero (r8b review, rule (b): zeros are never proof, and a few header bytes in a neighbour's boundary piece
            // prove nothing; another program's preallocated or sparse file never passes) and it is not longer than the
            // torrent's file. The claimed pieces read above count; a file they did
            // not prove is read on, piece by piece, until one proves it. Otherwise it proved nothing (somebody else's, or
            // damaged): never written into, the torrent's file takes a free name beside it, and the claimed pieces that
            // touch it are taken off its record (proveHeld). The whole proof needs one file proven at least (NoPieces)
            QList<int> unproven;
            QList<int> dropPieces;
            std::set<int> provenFiles;
            if (answer == PieceProof::Answer::Proven) {
                QList<int> order(wanted.cbegin(), wanted.cend());
                std::sort(order.begin(), order.end());
                for (int i : std::as_const(order)) {
                    const lt::file_index_t fi(i);
                    if (files.pad_file_at(fi) || files.file_size(fi) <= 0)
                        continue;
                    const QFileInfo there(paths.value(i));
                    if (!there.isSymLink() && (!there.exists() || (there.isFile() && there.size() == 0)))
                        continue;   // nothing at its name: nothing to write into
                    const bool plain = !there.isSymLink() && there.isFile();
                    bool own = plain && there.size() <= files.file_size(fi) && provenByRight(i);
                    if (plain && there.size() <= files.file_size(fi) && !own) {
                        const lt::piece_index_t first = files.map_file(fi, 0, 1).piece, last = files.map_file(fi, files.file_size(fi) - 1, 1).piece;
                        for (int p = static_cast<int>(first); p <= static_cast<int>(last) && !own; ++p) {
                            if (hashedRight.count(p) || hashedWrong.count(p))
                                continue;   // read already
                            if (!before(p)) {
                                answer = PieceProof::Answer::Stopped;
                                break;
                            }
                            bool right = false;
                            Share sh;
                            if (hashPiece(p, &right, &sh) && right)
                                countRight(p, sh);
                            else
                                hashedWrong.insert(p);
                            own = provenByRight(i);
                            if (!after(p)) {
                                answer = PieceProof::Answer::Stopped;
                                break;
                            }
                        }
                    }
                    if (answer == PieceProof::Answer::Stopped)
                        break;
                    if (own) {
                        provenFiles.insert(i);
                        continue;
                    }
                    unproven << i;
                    // (c) its claimed pieces go with it
                    const lt::piece_index_t first = files.map_file(fi, 0, 1).piece, last = files.map_file(fi, files.file_size(fi) - 1, 1).piece;
                    for (int p = static_cast<int>(first); p <= static_cast<int>(last); ++p)
                        if (p < have.size() && have.get_bit(lt::piece_index_t(p)) && !dropPieces.contains(p))
                            dropPieces << p;
                }
                const int proven = int(provenFiles.size());   // files wanted, at their names, proven
                if (answer == PieceProof::Answer::Proven && proven == 0)
                    answer = PieceProof::Answer::NoPieces;   // nothing proven its own (zeros, nothing on record): it stays held
                if (answer == PieceProof::Answer::Proven
                    && (hookEndRoot.isEmpty() ? mx::storageRootOf(pr->folder + QStringLiteral("/.")) : hookEndRoot) != root)
                    answer = PieceProof::Answer::DriveChanged;
                // [btaway-618] r8b review (M1), round 8c: the names as they were before the read, compared now (a change: this
                // round does not count) and kept for the compare at the release (proveHeld)
                if (hookMidPiece == -2)
                    hookWait();
                if (answer == PieceProof::Answer::Proven)
                    for (const auto &kv : pins)
                        if (pinOf(kv.second.first) != kv.second.second) {
                            answer = PieceProof::Answer::Changed;
                            changedInRead = kv.first;
                            break;
                        }
                if (hookMidPiece == -1)
                    hookWait();   // (the seam after the read: "a file replaced after the read")
                std::lock_guard<std::mutex> l(pr->mutex);
                pr->ownFiles = proven;
                pr->pins = std::move(pins);
                pr->changedAt = changedInRead;
            }
            {
                std::lock_guard<std::mutex> l(pr->mutex);
                pr->answer = answer;
                pr->checked = checked;
                pr->claimed = claimed;
                pr->wrong = wrong;
                pr->root = root;
                pr->unproven = unproven;
                pr->dropPieces = dropPieces;
            }
            pr->done.store(true);
        };
        m_proofs.insert(id, pr);
        try {
            if (m_proofThread.joinable())
                m_proofThread.join();
            m_proofThread = std::thread(work);
        } catch (const std::exception &) {   // no thread now: read at a later tick
            m_proofs.remove(id);
            m_proofQueue.prepend(id);
        }
        break;
    }
}

// [btaway-618] round 8 (a way out): Verify File (recheck) on a torrent held for its folder: with the folder there, its files
// are read again (the proof; also after the user put the right files there, and after one that did not prove); without
// it, refused. Resume of one held: nothing to do until its folder is back (the look at held folders adds it, and its
// row runs it then). Neither is queued behind the hold (defer: pendingOps that only its add would run)
bool Worker::heldAsked(Torrent *t, bool check)
{
    if (!t || t->inSession || t->removing || !t->later || t->folderWait.isEmpty() || t->holdForGood || t->taking)
        return false;
    const QString dir = t->folderWait;
    if (!check) {
        // [crashlie-618] r2 meets round 8 (the merge): a pause while it waits put `paused` into its add parameters
        // (pauseTorrent); the user's last word is this Resume: it is added running (a held upload-only one stays so: the
        // hold ends when its row runs it in the session)
        if (t->later->flags & lt::torrent_flags::paused) {
            t->stoppedFor = Torrent::Stopped::No;   // [btfix11-618] the pause queued for its add is taken back
            ++t->pausesTaken;
            t->later->flags &= ~lt::torrent_flags::paused;
            if (t->uploadHold)
                t->holdAuto = true;
            else
                t->later->flags |= lt::torrent_flags::auto_managed;
        }
        qCInfo(lcBt).noquote() << "torrent" << t->id.left(8) << "waits for its folder" << userText(QDir::toNativeSeparators(dir)) << ": a resume waits for it too";
        return true;
    }
    if (!QFileInfo(dir).isDir()) {
        qCInfo(lcBt).noquote() << "torrent" << t->id.left(8) << "waits for its folder" << userText(QDir::toNativeSeparators(dir)) << ": nothing to check there";
        return true;
    }
    m_proofFailed.remove(t->id);
    queueProof(*t, mx::storageRootOf(dir + QStringLiteral("/.")));
    qCInfo(lcBt).noquote() << "torrent" << t->id.left(8) << "waits for its folder" << userText(QDir::toNativeSeparators(dir))
                           << ": a check was asked for, the files there are read again";
    proveHeld();
    return true;
}

// [btaway-618] round 8 (M3): the proof of a torrent removed, or all at the end: cancelled (not decided), its thread joined
// (it sees the cancel at its next piece or wait: the end never waits for a whole read)
void Worker::cancelProof(const QString &id)
{
    for (auto it = m_proofs.begin(); it != m_proofs.end(); ++it) {
        if (!id.isEmpty() && it.key() != id)
            continue;
        it.value()->cancel.store(true);
        if (it.value()->cancelMs < 0)
            it.value()->cancelMs = m_clock.elapsed();
        if (m_gate && it.value()->job)
            m_gate->cancel(*it.value()->job);
    }
    if (id.isEmpty()) {
        // [btaway-618] r8b review (LOW): a read blocked on a dying disk must not hang the end: 3 s, then the thread is left
        // behind as the held looks are (it holds no `this`: its proof, the torrent's info, copies, the gate by shared_ptr)
        if (m_proofThread.joinable()) {
            QElapsedTimer waited;
            waited.start();
            const auto allDone = [this] {
                for (const auto &pr : std::as_const(m_proofs))
                    if (!pr->done.load())
                        return false;
                return true;
            };
            while (!allDone() && waited.elapsed() < 3000)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (allDone()) {
                m_proofThread.join();
            } else {
                qCWarning(lcBt) << "a read of a held torrent's files did not stop within 3 s (a disk that does not answer): it is left behind";
                m_proofThread.detach();
            }
        }
        m_proofs.clear();
        m_proofQueue.clear();
    } else {
        m_proofQueue.removeAll(id);
        m_proofChanged.remove(id);
    }
}

// [btaway-618] review item 4: the folder taken is on the drive it was on at the take (Torrent::takeDrive): the same place,
// and no identity of another drive (one of another kind, or none, read meanwhile cannot be told: the judge read the
// files there)
bool Worker::onTakeDrive(const Torrent &t, const QString &driveNow)
{
    if (driveNow.isEmpty())
        return false;
    if (t.takeDrive.isEmpty())
        return true;
    return mx::normalizedRoot(driveNow) == mx::normalizedRoot(t.takeDrive)
           && mx::compareIdentities(t.takeDrive, driveNow) != mx::IdentityMatch::Different;
}

// [btaway-618] a folder of downloads with data on record, as it is now: there or not, its drive, whether one of the
// files is there (with bytes), and so whether the download may go to libtorrent. At a start one look per folder: the
// downloads of a folder on a share that does not answer wait for it once, not once each (the answer is kept 30 s)
namespace {
// whether one of these paths is a file with bytes (it stops at the first)
bool anyThere(const QStringList &files)
{
    for (const QString &f : files) {
        const QFileInfo fi(f);
        if (fi.isFile() && fi.size() > 0)
            return true;
    }
    return false;
}
} // namespace

// [btaway-618] r8b review: the files it wants at their names, ALL of them (wantedFiles and claimedFiles give the first 16:
// a file past them was not seen, and the 0 % rule released a torrent with somebody else's files at names 17 and on). Made
// on the look's thread only when the first 16 found nothing; it stops at the first file found (anyThere)
std::function<QStringList()> Worker::allWanted(const lt::add_torrent_params &atp)
{
    lt::add_torrent_params few;   // what wantedFiles reads, not the resume data
    few.ti = atp.ti;
    few.renamed_files = atp.renamed_files;
    few.save_path = atp.save_path;
    few.file_priorities = atp.file_priorities;
    return [few] { return wantedFiles(few, std::numeric_limits<int>::max()); };
}

Worker::HeldFolder Worker::folderNow(const QString &save, const QString &noted, const QStringList &files, bool zero,
                                     const std::function<QStringList()> &all)
{
    HeldFolder h;
    h.there = QFileInfo(save).isDir();
    if (!h.there)
        return h;
    h.root = mx::storageRootOf(save + QStringLiteral("/."));
    h.filesThere = anyThere(files);
    h.release = mayRelease(noted, h);
    // [btaway-618] round 8: a torrent with nothing on record (0 %, its drive noted: round 6) at the same root read in another
    // kind or not read (CannotTell) with no file at its names: released, nothing of it or of anyone's can be written into
    // and a drive is mounted at that root (it would wait for ever when Linux reads the other kind from now on). Another
    // drive (Different) or the root below: it waits; a file at its names: held (nothing to prove it with)
    // [btaway-618] r8b review: "no file at its names" is told from EVERY file it wants (the 16 in `files` are only the
    // cheap first look): the full look runs only here, where it would release, and stops at the first file found; a
    // torrent it releases is not looked at again, one with a file found goes to its proof
    if (!h.release && zero && h.there && !h.filesThere && !h.root.isEmpty() && mx::normalizedRoot(noted) == mx::normalizedRoot(h.root)
        && mx::compareIdentities(noted, h.root) == mx::IdentityMatch::CannotTell) {
        if (all && anyThere(all()))
            h.filesThere = true;
        else
            h.release = true;
    }
    h.prove = !h.release && h.filesThere && !h.root.isEmpty();   // [btaway-618] round 8
    return h;
}

Worker::HeldFolder Worker::heldFolderNow(const QString &save, const QString &noted, const QStringList &files, bool zero,
                                         const std::function<QStringList()> &all)
{
    const qint64 now = m_clock.elapsed();
    auto it = m_folderAtStart.find(save);
    if (it == m_folderAtStart.end() || now - it->first > 30000) {
        HeldFolder h;
        h.there = QFileInfo(save).isDir();
        if (h.there)
            h.root = mx::storageRootOf(save + QStringLiteral("/."));
        it = m_folderAtStart.insert(save, {now, h});
    }
    HeldFolder h = it->second;
    if (!h.there)
        return h;
    h.filesThere = anyThere(files);
    h.release = mayRelease(noted, h);
    // [btaway-618] round 8: a torrent with nothing on record (0 %, its drive noted: round 6) at the same root read in another
    // kind or not read (CannotTell) with no file at its names: released, nothing of it or of anyone's can be written into
    // and a drive is mounted at that root (it would wait for ever when Linux reads the other kind from now on). Another
    // drive (Different) or the root below: it waits; a file at its names: held (nothing to prove it with)
    // [btaway-618] r8b review: "no file at its names" is told from EVERY file it wants (the 16 in `files` are only the
    // cheap first look): the full look runs only here, where it would release, and stops at the first file found; a
    // torrent it releases is not looked at again, one with a file found goes to its proof
    if (!h.release && zero && h.there && !h.filesThere && !h.root.isEmpty() && mx::normalizedRoot(noted) == mx::normalizedRoot(h.root)
        && mx::compareIdentities(noted, h.root) == mx::IdentityMatch::CannotTell) {
        if (all && anyThere(all()))
            h.filesThere = true;
        else
            h.release = true;
    }
    h.prove = !h.release && h.filesThere && !h.root.isEmpty();   // [btaway-618] round 8
    return h;
}

// [btaway-618] its files are there, on another drive than the one its data was noted on (a drive mounted over the noted
// place, as over a folder 6.17 made again below a mount point; a copy of them on another disk at the same place): its
// resume data describes the files it wrote, libtorrent would take these as holding those pieces when they only exist
// (verify_resume_data looks at the sizes of a seed's files only). They are checked in full, as after a cut move
// (Record::fullCheck): what they hold is counted, nothing is taken on trust. A second identity of the same drive (a
// uuid not readable at that moment) costs a check, nothing more
void Worker::checkInFullOnOtherDrive(Torrent &t, lt::add_torrent_params &atp, const QString &noted, const QString &now)
{
    if (mx::normalizedRoot(noted) == mx::normalizedRoot(now) && mx::volumeIdentityOf(noted) == mx::volumeIdentityOf(now))
        return;
    checkInFullNow(t, atp);
    qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "its files are on another drive than the one its data was written on:"
                           << "they are checked in full";
}

// nothing of its resume data is taken on trust: what the files hold is counted by a full check at the add
void Worker::checkInFullNow(Torrent &t, lt::add_torrent_params &atp)
{
    atp.have_pieces.clear();
    atp.verified_pieces.clear();
    atp.unfinished_pieces.clear();
    atp.flags &= ~lt::torrent_flags::seed_mode;
    t.replayed.clear();
    t.resumeTrusted = false;
    t.syncAll = true;
    t.fullCheckRunning = true;
    t.fullCheckDrive = true;
    t.rec.fullCheck = true;   // a stop before its end: checked in full again (settleCutMove)
}

// [btaway-618] round 6: "the files are here now" (Change Destination on a row held for its folder). The folder chosen is
// where its files are: the record's save path and drive become that folder's (written before anything else, so a stop
// meanwhile starts there), nothing of its resume data is trusted (checked in full there, checkInFullNow), and every
// file of it found there (wanted or not) is judged on a thread of its own before the add (leftoverIsOwn, review r6:
// every byte its pieces, zeros, or blocks its last resume data lists as written; read whole): a file that is not the
// torrent's keeps its name and is never written into or deleted (not in leftOwn), the
// torrent's file takes a free name beside it (takeJudged). Nothing is moved or copied; the folder of before is not
// touched if it comes back. It stays held (folderWait: the new folder) until the files are judged
// [btaway-618] not reachable in 6.18: see docs/status (Download::takeHeldAt refuses a torrent; the look judges no take:
// restoreRecord clears a take mark)
void Worker::takeHeldAt(const QString &id, const QString &dir, bool again)
{
    Torrent *t = find(id);
    if (!t || t->folderWait.isEmpty() || !t->later || t->removing || !t->later->ti) {
        qCInfo(lcBt) << "torrent" << id.left(8) << "is not held for its folder: the folder given is not taken";
        return;
    }
    lt::add_torrent_params &atp = *t->later;
    // [btaway-618] review r6: a second take while the files of the first are judged: the first judge's answer is dropped
    // (takeJudged takes only the judge in m_judges), this one is judged
    if (m_judges.contains(id))
        qCInfo(lcBt) << "torrent" << id.left(8) << "is taken somewhere else while the files of the first take are judged: that answer is dropped";
    // [btaway-618] review r6: the blocks its last resume data lists as written for pieces not whole (the judge's rule (b)),
    // before the full check forgets them (kept from the first take, or from the start of a take a stop cut)
    if (!t->taking)
        t->takeUnfinished = atp.unfinished_pieces;
    t->taking = true;
    t->rec.takePending = true;   // written with the new folder below: a start before the judge answers judges again
    const std::map<lt::piece_index_t, lt::bitfield> unfinished = t->takeUnfinished;
    // [btaway-618] review r6 re-check: the files wanted at its last resume data: only their listed blocks were written into
    // the file itself (those of an unwanted file went into the part file)
    QSet<int> blocksInFile;
    for (int i = 0; i < atp.ti->layout().num_files(); ++i)
        if (i < int(atp.file_priorities.size()) ? atp.file_priorities[std::size_t(i)] != lt::dont_download
                                                : !(atp.flags & lt::torrent_flags::default_dont_download))
            blocksInFile.insert(i);
    const QString before = QDir::cleanPath(QString::fromStdString(atp.save_path));
    const QString d = QDir::cleanPath(dir);
    const std::string save = QDir::toNativeSeparators(d).toStdString();
    atp.save_path = save;
    t->rec.savePath = d;
    checkInFullNow(*t, atp);
    // [btaway-618] review r6: the drive of the folder taken is noted by takeJudged(), in the one write with the judge's
    // answer and the end of takePending: a stop between any two writes leaves "taken, judge again" (this write) or "judged,
    // with its answer" (that one), never the new folder on its noted drive without either
    t->rec.origins.clear();   // [frag-611] of the files at the place before
    t->rec.absent.clear();
    t->rec.leftOwn.clear();
    t->folderWait = d;
    persistRecord(*t);
    qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "its files are taken where the user says they are now:" << userText(QDir::toNativeSeparators(d))
                              << "(it waited for" << userText(QDir::toNativeSeparators(before)) << "; nothing there is touched if it comes back);"
                              << "they are judged and checked in full there";
    TorrentSnapshot s = snapshotFromParams(atp, t->rec);
    s.folderWaiting = d;
    s.folderDrive = mx::storageRootOf(d + QStringLiteral("/."));
    s.takePending = true;   // [btaway-618] review r6: a delete meanwhile takes nothing there for the torrent's
    s.takeJudging = true;   // [btaway-618] review r6 re-check: its row says it is being checked, not waiting for a folder
    postFor(*t, [sink = m_sink, snaps = QList<TorrentSnapshot>{s}] { sink->wSnapshots(snaps); });
    // where each file is (its name in the record, or the torrent's)
    const lt::file_storage &fs = atp.ti->layout();
    QMap<int, QString> paths;
    for (int i = 0; i < fs.num_files(); ++i) {
        const auto r = atp.renamed_files.find(lt::file_index_t(i));
        paths.insert(i, r != atp.renamed_files.end()
                            ? QDir::cleanPath(QDir(d).filePath(QDir::fromNativeSeparators(QString::fromStdString(r->second))))
                            : QDir::cleanPath(QDir::fromNativeSeparators(QString::fromStdString(fs.file_path(lt::file_index_t(i), save)))));
    }
    // [btaway-618] review r6 re-check: the drive of the folder taken now: its answer adds it only if the folder is there on
    // that drive then (takeJudged); a take judged again keeps the drive of the take the user made
    if (!again || t->takeDrive.isEmpty())
        t->takeDrive = mx::storageRootOf(d + QStringLiteral("/."));
    const QString partFile = QDir(d).filePath(QLatin1Char('.') + id + QStringLiteral(".parts"));
    auto judge = std::make_shared<FileJudge>();
    judge->gen = ++t->takeGen;
    m_judges.insert(id, judge);
    const std::shared_ptr<const lt::torrent_info> ti = atp.ti;
    // [btaway-618] review r6, test seam (MX_TEST_HOOKS builds only): the judge waits while this file is there
#ifdef MX_TEST_HOOKS
    // (also while "<that file>.<the folder taken's name>" is there: one take held, another not); MX_TEST_JUDGE_SLOW_MS: each
    // judge takes that much longer (a judge longer than a look at held folders)
    const QString holdWhile = qEnvironmentVariable("MX_TEST_JUDGE_HOLD");
    const QString holdThis = holdWhile.isEmpty() ? QString() : holdWhile + QLatin1Char('.') + QFileInfo(d).fileName();
    const int slowMs = qEnvironmentVariableIntValue("MX_TEST_JUDGE_SLOW_MS");
#else
    const QString holdWhile, holdThis;
    const int slowMs = 0;
#endif
    try {
        std::thread([judge, ti, paths, unfinished, holdWhile, holdThis, slowMs, blocksInFile, partFile] {
            while (!holdWhile.isEmpty() && (QFileInfo::exists(holdWhile) || QFileInfo::exists(holdThis)))
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (slowMs > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(slowMs));
            const lt::file_storage &files = ti->layout();
            const lt::typed_bitfield<lt::piece_index_t> none;
            const auto pathOf = [&paths](int k) { return paths.value(k); };
            QList<int> ours, theirs;
            QMap<int, QString> why;
            for (int i = 0; i < files.num_files(); ++i) {
                const lt::file_index_t fi(i);
                const QString p = paths.value(i);
                const QFileInfo there(p);
                if (files.pad_file_at(fi) || files.file_size(fi) <= 0 || (!there.exists() && !there.isSymLink()))
                    continue;
                QString w;
                static const std::map<lt::piece_index_t, lt::bitfield> noBlocks;
                if (leftoverIsOwn(*ti, none, blocksInFile.contains(i) ? unfinished : noBlocks, i, p, pathOf, &w, true,
                                  std::numeric_limits<qint64>::max(), nullptr, partFile, &blocksInFile)) {
                    ours << i;
                } else {
                    theirs << i;
                    why.insert(i, w);
                }
            }
            {
                std::lock_guard<std::mutex> l(judge->mutex);
                judge->ours = ours;
                judge->theirs = theirs;
                judge->why = why;
            }
            judge->done.store(true);
        }).detach();
    } catch (const std::exception &e) {   // no thread now: judged here
        qCWarning(lcBt) << "the judging of the files could not start a thread:" << e.what() << "; judged on this one";
        m_judges.remove(id);
        auto here = std::make_shared<FileJudge>();
        here->gen = t->takeGen;
        const lt::typed_bitfield<lt::piece_index_t> none;
        const auto pathOf = [&paths](int k) { return paths.value(k); };
        for (int i = 0; i < fs.num_files(); ++i) {
            const QFileInfo there(paths.value(i));
            if (fs.pad_file_at(lt::file_index_t(i)) || fs.file_size(lt::file_index_t(i)) <= 0 || (!there.exists() && !there.isSymLink()))
                continue;
            QString w;
            static const std::map<lt::piece_index_t, lt::bitfield> noBlocks;
            if (leftoverIsOwn(*ti, none, blocksInFile.contains(i) ? unfinished : noBlocks, i, paths.value(i), pathOf, &w, true,
                              std::numeric_limits<qint64>::max(), nullptr, partFile, &blocksInFile)) {
                here->ours << i;
            } else {
                here->theirs << i;
                here->why.insert(i, w);
            }
        }
        here->done.store(true);
        m_judges.insert(id, here);
    }
}

// [btaway-618] round 6: the torrent's file i takes a free name beside the file at its name (somebody else's, never
// touched: never another file's name of the torrent either, otherNamesIn), before the add. The new path
QString Worker::freeNameBeside(Torrent &t, lt::add_torrent_params &atp, int i)
{
    const lt::file_storage &fs = atp.ti->layout();
    const std::string save = atp.save_path;
    const QString path = QDir::cleanPath(QDir::fromNativeSeparators(QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(i), save))));
    const QFileInfo there(path);
    const QString to = QDir(there.absolutePath()).filePath(mx::names::freeName(there.absolutePath(), there.fileName(),
                                                                                otherNamesIn(fs, t.rec.names, i, there.absolutePath(), save)));
    const QString rel = QDir(QString::fromStdString(save)).relativeFilePath(to);
    t.rec.names.insert(i, rel);
    atp.renamed_files[lt::file_index_t(i)] = QDir::toNativeSeparators(rel).toStdString();
    t.rec.freeNamed.insert(i);
    t.rec.origins.remove(i);
    t.rec.leftOwn.remove(i);
    return to;
}

// [btaway-618] round 6 (the general rule): a finished torrent at a start, before its add. A file wanted that changed
// while OctoMX did not run (its origin or the identity it was judged with differs: another file there, or written
// since) or is longer than the torrent's: judged (leftoverIsOwn, one piece that hashes right makes it the torrent's;
// at most 256 MiB read). The torrent's: checked in full (its resume data claims what it held before). Somebody else's:
// never written into, the torrent's file takes a free name beside it (and is missing: the check finds it so). A file
// shorter than the torrent's: checked in full (libtorrent checks that only for a torrent that has every piece). What
// the check finds missing is not fetched by itself (holdInParams). A file with nothing noted about it (a record before
// 6.11, a file system without change times) is taken as before
bool Worker::judgeChangedAtStart(Torrent &t, lt::add_torrent_params &atp)
{
    if (!atp.ti || !atp.ti->is_valid())
        return false;
    const lt::file_storage &fs = atp.ti->layout();
    const std::string save = atp.save_path;
    const auto pathOf = [&](int k) { return QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(k), save)); };
    const lt::typed_bitfield<lt::piece_index_t> none;
    const std::map<lt::piece_index_t, lt::bitfield> noBlocks;   // (the positive proof: no listed blocks, no zeros)
    bool full = false, noted = false, gone = false;
    for (int i = 0; i < fs.num_files(); ++i) {
        const lt::file_index_t fi(i);
        if (fs.pad_file_at(fi) || fs.file_size(fi) <= 0
            || (std::size_t(i) < atp.file_priorities.size() && atp.file_priorities[std::size_t(i)] == lt::dont_download))
            continue;
        const QString path = pathOf(i);
        const QFileInfo info(path);
        if (!info.exists() && !info.isSymLink()) {
            gone = true;
            continue;   // libtorrent finds it missing (its resume data is not taken)
        }
        const mx::FileIdentity now = mx::fileIdentityOf(path);
        bool changed = false;
        if (t.rec.changedKept.contains(i)) {   // round 8c: kept at its name before: read again only when it changed again
            const mx::FileIdentity o = mx::FileIdentity::fromVariant(t.rec.changedKept.value(i));
            if (now.known && o.sameFile(now) && now.changed == o.changed && info.size() == fs.file_size(fi))
                continue;   // as it was read (the hold stays: its resume data says what it holds)
            changed = true;
        } else if (t.rec.origins.contains(i) && t.rec.origins.value(i).contains(QStringLiteral("changed"))) {
            const mx::FileIdentity o = mx::FileIdentity::fromVariant(t.rec.origins.value(i));
            changed = now.known && (!o.sameFile(now) || (now.changed != 0 && o.changed != 0 && now.changed != o.changed));
        } else if (t.rec.leftOwn.contains(i)) {
            const mx::FileIdentity o = mx::FileIdentity::fromVariant(t.rec.leftOwn.value(i));
            changed = now.known && (!o.sameFile(now) || (now.changed != 0 && o.changed != 0 && now.changed != o.changed));
        }
        const bool longer = info.size() > fs.file_size(fi);
        if (info.size() < fs.file_size(fi))
            full = true;
        if (!changed && !longer)
            continue;
        QString whyNot;
        int unexplained = 0, excused = 0;
        bool own = !longer && leftoverIsOwn(*atp.ti, none, noBlocks, i, path, pathOf, &whyNot, true, 256LL * 1024 * 1024, &unexplained,
                                            QString(), nullptr, &excused);
        // [btfix11-618] this file changed (its identity or its time), so a verdict that rests on edge pieces nobody can check
        // (shared with a file of the torrent that is not there) is no proof: an edit at its start or end sits exactly there.
        // It is not the torrent's (never written into): kept as changed at the same size, a free name beside it otherwise.
        // Only a positive proof with every piece of it judged makes it the torrent's (Record::leftOwn: may be written into)
        if (own && excused > 0) {
            own = false;
            whyNot = QStringLiteral("its pieces shared with a file of the torrent that is not there cannot be checked");
        }
        if (own) {
            full = true;
            if (now.known)
                t.rec.leftOwn.insert(i, now.toVariant());
            t.rec.origins.remove(i);
            noted = true;
            qCWarning(lcBt) << "torrent" << t.id.left(8) << "file" << i << "changed while OctoMX did not run and is still the torrent's: it is checked in full";
            continue;
        }
        // [btaway-618] round 8c (the meeting with the crash rule): a plain file of the same size keeps its name: checked
        // in full (only right pieces are given), held (nothing fetched, nothing written). After a stop that was not proper a
        // file with half-written pieces is repaired in place by the engine's check; the engine tells damage from the user's
        // change by the file's time. Nothing is written into it unless a check is asked for in this session (letFetch)
        if (!longer && !t.rec.noRow && info.size() == fs.file_size(fi) && info.isFile() && !info.isSymLink() && now.known) {
            full = true;
            noted = true;
            t.rec.changedKept.insert(i, now.toVariant());
            t.rec.origins.remove(i);
            t.rec.leftOwn.remove(i);
            qCWarning(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << "changed while OctoMX did not run (" << whyNot
                                      << "): it keeps its name and is checked in full; nothing is written into it unless a check is asked for";
            continue;
        }
        if (longer)
            whyNot = QStringLiteral("longer than the torrent's file");
        const QString to = freeNameBeside(t, atp, i);
        full = true;
        noted = true;
        qCWarning(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << "changed while OctoMX did not run and is not the torrent's ("
                                  << whyNot << "): it is not touched, the torrent's file is" << userText(QFileInfo(to).fileName())
                                  << "(not fetched by itself)";
    }
    if (full) {
        checkInFullNow(t, atp);
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "is finished and a file of it changed while OctoMX did not run: it is checked in full";
    }
    if (noted || full)
        persistRecord(t);
    return gone;
}

// [btaway-618] round 6: the answers of the judging threads (takeHeldAt): the files that are not the torrent's keep their
// names and the torrent's take free names beside them (never another file's of it: otherNamesIn); the torrent's are
// noted (Record::leftOwn: the free-name pass at the add does not take them for somebody else's), then it is added
void Worker::takeJudged()
{
    for (auto it = m_judges.begin(); it != m_judges.end();) {
        const std::shared_ptr<FileJudge> judge = it.value();
        if (!judge->done.load()) {
            ++it;
            continue;
        }
        const QString id = it.key();
        it = m_judges.erase(it);
        Torrent *t = find(id);
        if (!t || !t->later || t->removing || !t->later->ti)
            continue;
        if (!t->taking || judge->gen != t->takeGen) {   // [btaway-618] review r6 re-check: of an earlier take, or of an add gone
            qCInfo(lcBt) << "torrent" << id.left(8) << "an answer of the judge of an earlier take is dropped";
            continue;
        }
        QList<int> ours, theirs;
        QMap<int, QString> why;
        {
            std::lock_guard<std::mutex> l(judge->mutex);
            ours = judge->ours;
            theirs = judge->theirs;
            why = judge->why;
        }
        lt::add_torrent_params &atp = *t->later;
        const lt::file_storage &fs = atp.ti->layout();
        const std::string save = atp.save_path;
        // [btaway-618] review r6 re-check: added only into the folder taken, there now on the drive it was on at the take
        // (the stick pulled out again during the judge, the share gone: libtorrent would make the folder again at that
        // place and fetch everything into it). Else it stays held as taken: takePending stays, nothing of the answer is
        // noted, the drive is not noted; the look at held folders judges again once the folder is back on that drive
        {
            const QString saveDir = QDir::cleanPath(QString::fromStdString(save));
            const QString driveNow = QFileInfo(saveDir).isDir() ? mx::storageRootOf(saveDir + QStringLiteral("/.")) : QString();
            if (!onTakeDrive(*t, driveNow)) {
                qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "the folder it was taken in is not there now (or on another drive):"
                                          << userText(QDir::toNativeSeparators(saveDir)) << "; it is not added, it waits for that folder and is judged again";
                TorrentSnapshot w = snapshotFromParams(atp, t->rec);   // its row: waiting for its folder again
                w.folderWaiting = t->folderWait;
                w.takePending = true;
                heldFlags(*t, w);
                postFor(*t, [sink = m_sink, snaps = QList<TorrentSnapshot>{w}] { sink->wSnapshots(snaps); });
                continue;
            }
        }
        for (int i : std::as_const(ours)) {
            const auto r = atp.renamed_files.find(lt::file_index_t(i));
            const QString path = r != atp.renamed_files.end()
                                     ? QDir::cleanPath(QDir(QString::fromStdString(save)).filePath(QDir::fromNativeSeparators(QString::fromStdString(r->second))))
                                     : QDir::cleanPath(QDir::fromNativeSeparators(QString::fromStdString(fs.file_path(lt::file_index_t(i), save))));
            if (const mx::FileIdentity fid = mx::fileIdentityOf(path); fid.known)
                t->rec.leftOwn.insert(i, fid.toVariant());
        }
        for (int i : std::as_const(theirs)) {
            const QString to = freeNameBeside(*t, atp, i);
            const QString whyNot = why.value(i);
            qCWarning(lcBt).noquote() << "torrent" << id.left(8) << "file" << i << "in the folder taken: the file under its name is not the torrent's ("
                                      << whyNot << "): it is not touched, the torrent's file is" << userText(QFileInfo(to).fileName());
        }
        qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "the files in the folder taken are judged:" << ours.size() << "the torrent's,"
                               << theirs.size() << "somebody else's; it is added and checked in full there";
        t->folderWait.clear();
        t->taking = false;   // [btaway-618] review r6: judged, the one release of a take
        t->takeUnfinished.clear();
        t->rec.takePending = false;   // one write: the answer (names, freeNamed, leftOwn), the drive, the end of the mark
        t->rec.dataDrive = mx::storageRootOf(QDir::cleanPath(QString::fromStdString(save)) + QStringLiteral("/."));
        t->rec.dataDriveOf = QDir::cleanPath(QString::fromStdString(save));
        persistRecord(*t);
        QTimer::singleShot(0, this, [this, id] { releaseTorrent(id); });
    }
}

// [btaway-618] the drive its data is written on (Record::dataDrive), noted in a folder that has none noted (a new
// download, one moved), once its folder is there (round 6: also before it has data): looked at once per folder and run
void Worker::noteDataDrive(Torrent &t, qint64 nowMs)
{
    Q_UNUSED(nowMs);
    if (!t.haveStatus || t.st.save_path.empty() || !t.rec.seededPath.isEmpty() || t.rec.noRow
        || t.st.state == lt::torrent_status::checking_files || t.st.state == lt::torrent_status::checking_resume_data)
        return;
    const QString save = QDir::cleanPath(QString::fromStdString(t.st.save_path));
    // [btaway-618] round 6: also with nothing written yet, when its folder is there (a later start with its drive away
    // holds it, restoreRecord()); looked at once more when it has data (its folder may be made only then)
    const QString looked = t.st.total_done <= 0 ? save + QStringLiteral("|empty") : save;
    if (t.driveLookedFor == looked)
        return;
    t.driveLookedFor = looked;
    if (t.rec.dataDriveOf == save && !t.rec.dataDrive.isEmpty())
        return;
    if (!QFileInfo(save).isDir())
        return;
    const QString root = mx::storageRootOf(save + QStringLiteral("/."));
    if (root.isEmpty())
        return;
    t.rec.dataDrive = root;
    t.rec.dataDriveOf = save;
    persistRecord(t);
}

// [btaway-618] the downloads held for their folder (restoreRecord()): every 10 s each folder is looked at on a thread of
// its own (a network share that does not answer, a hard-mounted NFS share, holds only that thread: never this one, the
// window's, or the look at another folder). No second look at a folder while one is out: a look that hangs keeps its
// downloads held, and nothing more is started for it. The answer is taken at a later tick. A folder that is there again
// (on its drive, or with its files): the download is added as it was
void Worker::lookHeldFolders(qint64 nowMs)
{
    takeJudged();   // [btaway-618] round 6
    proveHeld();    // [btaway-618] round 8
    for (auto it = m_heldLooks.begin(); it != m_heldLooks.end();) {
        const std::shared_ptr<HeldLook> look = it.value();
        if (!look->done.load()) {
            ++it;
            continue;
        }
        const QString lookDir = it.key();
        it = m_heldLooks.erase(it);
        const QHash<QString, HeldFolder> seen = [&] {
            std::lock_guard<std::mutex> l(look->mutex);
            return look->seen;
        }();
        for (auto s = seen.cbegin(); s != seen.cend(); ++s) {
            Torrent *t = find(s.key());
            // [btaway-618] review r6: a look at another folder than the one it waits for now (a look out when the user took it
            // somewhere else) decides nothing; a take whose files are being judged is released by takeJudged() alone
            if (!t || t->folderWait.isEmpty() || !t->later || t->removing || t->folderWait != lookDir || m_judges.contains(t->id)
                || t->holdForGood)   // [btaway-618] round 8
                continue;
            if (!s.value().release) {
                if (s.value().prove && !t->taking)   // [btaway-618] round 8: its files there on a drive not proven its own
                    queueProof(*t, s.value().root);
                continue;
            }
            if (t->taking && !onTakeDrive(*t, mx::storageRootOf(t->folderWait + QStringLiteral("/."))))
                continue;   // [btaway-618] review r6 re-check: another drive there now than at the take: it waits (or a new take)
            if (t->taking) {   // a take a stop cut before its judge answered: its folder is there, judged now
                if (mx::kTorrentTakeOff)
                    continue;   // [btaway-618] not reachable in 6.18: no judge is started (restoreRecord clears a take's mark)
                qCInfo(lcBt).noquote() << "torrent" << t->id.left(8) << "the folder it was taken in is there:" << userText(QDir::toNativeSeparators(t->folderWait))
                                       << "; its files are judged again before it is added";
                const QString id = t->id, dir = t->folderWait;
                QTimer::singleShot(0, this, [this, id, dir] { takeHeldAt(id, dir, true); });
                continue;
            }
            qCInfo(lcBt).noquote() << "torrent" << t->id.left(8) << "its folder is back:" << userText(QDir::toNativeSeparators(t->folderWait)) << "; it is added now";
            const bool zero = nothingOnRecord(*t, *t->later);   // [btaway-618] round 8: released by the rule for 0 % (folderNow)
            if ((s.value().filesThere || zero) && !s.value().root.isEmpty()) {
                if (!zero && t->rec.dataDriveOf == t->folderWait && !t->rec.dataDrive.isEmpty() && t->rec.dataDrive != s.value().root)
                    checkInFullOnOtherDrive(*t, *t->later, t->rec.dataDrive, s.value().root);
                t->rec.dataDrive = s.value().root;
                t->rec.dataDriveOf = t->folderWait;
                persistRecord(*t);
            }
            // [btfix11-618] the start could not look at its files (the folder was not there): one written in place while it was
            // away has the inode and the birth time noted, and only its change time tells that it is not libtorrent's any
            // more; the pass before the add (freeNamesForUnwanted) relies on that look, else the user's file was written into
            checkOriginsAtStart(*t, t->later->save_path);
            t->folderWait.clear();
            const QString id = t->id;
            QTimer::singleShot(0, this, [this, id] { releaseTorrent(id); });
        }
    }
    struct Ask { QString id, noted; QStringList files; bool zero = false; std::function<QStringList()> all; };
    QHash<QString, std::vector<Ask>> byDir;
    for (const auto &kv : m_t) {
        const Torrent &t = kv.second;
        if (t.folderWait.isEmpty() || !t.later || t.removing || m_heldLooks.contains(t.folderWait) || m_judges.contains(t.id)   // [btaway-618] review r6
            || m_proofs.contains(t.id) || m_proofQueue.contains(t.id) || t.holdForGood   // [btaway-618] round 8
            || nowMs - m_heldLookMs.value(t.folderWait, -1000000) < 10000)
            continue;
        const bool zero = nothingOnRecord(t, *t.later);   // [btaway-618] round 8
        byDir[t.folderWait].push_back({t.id, t.rec.dataDriveOf == t.folderWait ? t.rec.dataDrive : QString(),
                                       zero ? wantedFiles(*t.later) : claimedFiles(*t.later, 16, &t.claimedHave), zero,
                                       zero ? allWanted(*t.later) : std::function<QStringList()>()});
    }
    // [btaway-618] test seam (tst_bt_drop; MX_TEST_HOOKS builds only): the look at a folder whose path holds this text
    // does not come back
    // At most kMaxHeldLooks looks are out at a time (a look that hangs keeps its place); the other folders are asked at a
    // later tick, when a place is free (tests: MX_TEST_HELD_LOOK_MAX)
    int maxLooks = kMaxHeldLooks;
#ifdef MX_TEST_HOOKS
    const QString hang = qEnvironmentVariable("MX_TEST_HELD_LOOK_HANG");
    if (const int m = qEnvironmentVariableIntValue("MX_TEST_HELD_LOOK_MAX"); m > 0)
        maxLooks = m;
#else
    const QString hang;
#endif
    for (auto d = byDir.cbegin(); d != byDir.cend() && m_heldLooks.size() < maxLooks; ++d) {
        const QString dir = d.key();
        const std::vector<Ask> asks = d.value();
        const bool hangs = !hang.isEmpty() && dir.contains(hang);
        auto look = std::make_shared<HeldLook>();
        try {
            std::thread([look, dir, asks, hangs] {
                while (hangs)
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                QHash<QString, HeldFolder> seen;
                bool there = true;
                for (const Ask &a : asks) {
                    const HeldFolder h = there ? folderNow(dir, a.noted, a.files, a.zero, a.all) : HeldFolder();
                    there = h.there;   // a folder that is not there: looked at once
                    seen.insert(a.id, h);
                }
                {
                    std::lock_guard<std::mutex> l(look->mutex);
                    look->seen = seen;
                }
                look->done.store(true);
            }).detach();
        } catch (const std::exception &e) {   // no thread now (the system's limit): it stays held, looked at again later
            qCWarning(lcBt) << "the look at a held folder could not start:" << e.what();
            m_heldLookMs.insert(dir, nowMs);
            continue;
        }
        m_heldLooks.insert(dir, look);
        m_heldLookMs.insert(dir, nowMs);
    }
}

void Worker::releaseTorrent(const QString &id)
{
    Torrent *t = find(id);
    if (!m_ses || !t || !t->later || t->behindProbe)   // [probe-604] behind a fetch: added when it has left
        return;
    if (!t->folderWait.isEmpty() && !t->removing)   // [btaway-618] held for its folder: only lookHeldFolders() releases it
        return;   // (round 6: or takeJudged(); round 8: or proveHeld())
    if (t->holdForGood && !t->removing)   // [btaway-618] round 8: never added by itself
        return;
    // [btaway-618] review r6: the one place that adds a held torrent: a taken one only with its judge's answer (takeJudged
    // clears `taking`). Never broken by design; if it is, it is refused here, not added
    if (t->taking && !t->removing) {
        qCWarning(lcBt) << "torrent" << id.left(8) << "is not added: the files in the folder it was taken in are not judged yet";
        return;
    }
    // [i2p-1] moved to or from "only": the new session starts a random time later, so that the moment the
    // address leaves one side and the moment it comes to the other cannot be put together
    if (const qint64 wait = t->rec.startAfter - QDateTime::currentMSecsSinceEpoch(); wait > 0 && !t->removing) {
        QTimer::singleShot(int(qMin<qint64>(wait, 24 * 3600000LL)), this, [this, id] { releaseTorrent(id); });
        return;
    }
    if (t->rec.startAfter) {
        t->rec.startAfter = 0;
        persistRecord(*t);
    }
    if (stillLeaving(id)) {   // [readd-617] an earlier add of it is still in libtorrent: after it (leavingNext())
        t->afterLeaving = true;
        return;
    }
    const auto atp = std::exchange(t->later, nullptr);
    if (t->removing) {   // removed meanwhile
        tellRemoved(*t);
        m_t.erase(id);
        bookDrop(id);   // [i77-618]
    } else {
        // [i77c-618] a file of it may have left the shared list (its folder came back, or its wait ended, while the list
        // waits for the disk), or did (unshared while the folder was away): added held, as holdUnsure() holds one in the
        // session; its next check of sharing decides (it stops one whose file is not shared before it gives a byte)
        if (!t->unsureHold && unsureFileOf(*t)) {
            t->unsureHold = true;
            t->unsureRan = !(atp->flags & lt::torrent_flags::paused);
            t->unsureAuto = bool(atp->flags & lt::torrent_flags::auto_managed);
            atp->flags = (atp->flags | lt::torrent_flags::paused) & ~lt::torrent_flags::auto_managed;
            t->sharingChecked = false;
            qCInfo(lcBt) << "torrent" << id.left(8) << "held: a file of it is not in the shared list now, its next check decides";
        }
        sessionAdd(*t, std::move(*atp));   // [probe-604]
    }
}

// [i77c-618] a file it shares, or covers without its row, that may have left the shared list (m_unsurePaths)
bool Worker::unsureFileOf(const Torrent &t) const
{
    if (!m_haveSharing)
        return false;
    // a file it shared that the list holds as unsure, or no longer holds (review M1: an unsure file of another size is
    // surely gone; one that left the list while the torrent waited for its folder is stopped by the check, not served)
    const auto out = [this, &t](const QString &p) {
        const QString q = listedAs(t, p);   // [btfix11-618]
        return m_unsurePaths.contains(q) || (!m_sharedPaths.contains(q) && !m_heldPaths.contains(q));
    };
    if (!t.rec.seededPath.isEmpty())
        return out(t.rec.seededPath) && !m_offlineSeeds.contains(t.id);
    // (a file it shared at another place than its folder now, before it was taken somewhere else (takeHeldAt): not its
    // file any more, the next check forgets it; no reason to hold it)
    const QString save = t.rec.savePath.isEmpty() ? QString() : QDir::cleanPath(t.rec.savePath) + QLatin1Char('/');
    for (const QString &p : t.rec.sharedFiles)
        if ((t.rec.notShared || save.isEmpty() || p.startsWith(save)) && out(p))   // [btfix11-618] unshared: the check decides
            return true;
    if (const auto st = m_rowStamps.constFind(t.id); t.rec.noRow && st != m_rowStamps.cend())
        for (auto it = st->cbegin(); it != st->cend(); ++it)
            if (out(it.key()))
                return true;
    return false;
}

void Worker::setI2pAlso(const QString &id, bool also)
{
    Torrent *t = find(id);
    if (defer(t, [this, id, also] { setI2pAlso(id, also); }))
        return;
    if (!t || !t->inSession)
        return;
    t->rec.i2p = also ? 1 : 0;
    persistRecord(*t);
    lt::add_torrent_params p;   // what prepareI2p() adds
    p.ti = std::const_pointer_cast<lt::torrent_info>(t->ti);
    prepareI2p(p, m_cfg, t->rec);
    std::vector<lt::announce_entry> tr = t->h.trackers();
    if (also)
        t->h.unset_flags(lt::torrent_flags::i2p_torrent);
    else
        for (const QString &u : m_cfg.i2pTrackers)
            tr.erase(std::remove_if(tr.begin(), tr.end(), [&](const lt::announce_entry &e) { return qs(e.url) == u; }), tr.end());
    for (const std::string &u : p.trackers)
        if (std::none_of(tr.begin(), tr.end(), [&](const lt::announce_entry &e) { return e.url == u; }))
            tr.emplace_back(u);
    t->h.replace_trackers(tr);
    t->resumeDirty = true;
}

// link: from a magnet link (an index), not from a .torrent file
void Worker::mergeTrackers(const QString &id, const std::vector<std::string> &trackers, bool link)
{
    Torrent *t = find(id);
    if (defer(t, [this, id, trackers, link] { mergeTrackers(id, trackers, link); }))
        return;
    if (!t || !t->inSession || (link && t->ti && t->ti->priv()))   // [trk-1] never public trackers for a private torrent
        return;
    for (const std::string &u : trackers)
        if (t->rec.trackers.allows(qs(u))   // [trk-1] a tracker the user removed stays removed
            && (!m_cfg.i2pOnly || isI2pTracker(u)))   // [i2p-1] the hidden session knows only trackers inside I2P
            t->h.add_tracker(lt::announce_entry(u));
    t->resumeDirty = true;
}

void Worker::endUploads(const QString &id, const TypedText &why)
{
    QList<TransferInfo> changed;
    QStringList finished;
    for (auto it = m_up.begin(); it != m_up.end();) {
        if (it->second.info.hashes.btih.toHex() != id.toLatin1()) {
            ++it;
            continue;
        }
        TransferInfo fin = it->second.info;
        fin.rateUpBps = 0;
        fin.etaSec = -1;
        fin.state = TransferState::Error;
        fin.statusText = why;
        if (!fin.sources.isEmpty()) {
            fin.sources.first().rateBps = 0;
            fin.sources.first().statusText = why;
        }
        changed << fin;
        finished << fin.id;
        it = m_up.erase(it);
    }
    m_upMem.torrentGone(id);
    if (!finished.isEmpty())
        post([sink = m_sink, changed, finished] { sink->wUploads(changed, finished); });
}

namespace {
QString canonicalFile(const QString &path)
{
    const QFileInfo fi(path);
    const QString c = fi.canonicalFilePath();
    return c.isEmpty() ? QDir::cleanPath(fi.absoluteFilePath()) : c;
}
} // namespace

void Worker::applySharing(const QSet<QString> &sharedPaths, const QSet<QString> &offlineSeeds, const FolderNets &nets,
                          const QSet<QString> &heldPaths, bool heldKnown, const QSet<QString> &unsurePaths)
{
    m_sharedPaths = sharedPaths;
    m_unsurePaths = unsurePaths;
    m_heldPaths = heldPaths;   // [mine-614b]
    m_heldKnown = m_heldKnown || heldKnown;
    m_offlineSeeds = offlineSeeds;   // [iss-47] B6
    m_nets = nets;                   // [net-611] G4
    m_haveSharing = true;
    checkRowless();   // [seed-611]
    QStringList back, rowBack;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        t.sharingChecked = false;
        if (rowlessHeld(t, &rowBack))   // [seed-611]
            continue;
        // [seedkeep-617] and its file is there: the library's first list at a start comes from its records, before its
        // scan has found a file away (below a shared folder that is there); such a file is not offered meanwhile
        if (t.later && t.rec.notShared && !t.rec.seededPath.isEmpty() && !t.removing && !m_offlineSeeds.contains(kv.first)
            && !m_unsurePaths.contains(t.rec.seededPath) && QFileInfo::exists(t.rec.seededPath)) {
            back << kv.first;   // [iss-47] B6 held since the start (restoreRecord()): its file is in the list again
            continue;
        }
        // [btfix11-618] added a moment ago and without its first status yet (checkSharing waits for it): held as one that is
        // added now (releaseTorrent), not served meanwhile; its check decides
        if (t.inSession && !t.haveStatus && !t.removing && !t.unsureHold && !t.rec.notShared && unsureFileOf(t))
            holdUnsure(t, true);
        checkSharing(t);
    }
    for (const QString &id : std::as_const(back)) {
        Torrent *t = find(id);
        t->rec.notShared = false;
        persistRecord(*t);
        if (!t->rec.seedPaused)
            t->later->flags &= ~lt::torrent_flags::paused;
        qCInfo(lcBt) << "library seed" << id << "seeds again: its folder is back";
        releaseTorrent(id);
    }
    releaseRowless(rowBack);   // [seed-611]
}

// [seed-611] A torrent the program stops tells its trackers "stopped", but libtorrent sends that only to a tracker
// whose last announce has been answered (announce_with_tracker() passes over one still waiting): a torrent paused
// while its "completed" of a moment ago, or a regular announce, is on its way stops without a word to that tracker.
// Such a torrent is held at 1 B/s each way and paused once every tracker has answered or failed (the tracker alerts,
// tick()), at most 10 s later, and only if still: a stop that no longer holds then (the folder switched on again)
// lets it run on
void Worker::pauseTellingTrackers(Torrent &t, std::function<bool(const Torrent &)> still, Torrent::Stopped what)
{
    forgetRuns(t);   // [btfix11-618] nothing noted before runs it
    if (what != Torrent::Stopped::No)
        t.stoppedFor = what;
    t.h.unset_flags(lt::torrent_flags::auto_managed);
    if (!announceInFlight(t)) {
        t.h.pause();
        if (t.pauseByMs >= 0) {
            t.pauseByMs = -1;
            t.pauseWhen = {};
            t.h.set_upload_limit(0);
            t.h.set_download_limit(0);
        }
        return;
    }
    if (t.pauseByMs < 0) {
        t.pauseByMs = m_clock.elapsed() + 10000;
        t.h.set_upload_limit(1);
        t.h.set_download_limit(1);
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "is paused when its trackers have answered the announce on its way";
    }
    t.pauseWhen = std::move(still);
}

bool Worker::announceInFlight(const Torrent &t) const
{
    try {
        for (const lt::announce_entry &ae : t.h.trackers())
            for (const lt::announce_endpoint &ep : ae.endpoints)
                for (const lt::announce_infohash &ih : ep.info_hashes)
                    if (ih.updating)
                        return true;
    } catch (const std::exception &) {
    }
    return false;
}

void Worker::pauseWaited(Torrent &t, bool timeUp)
{
    if (t.pauseByMs < 0 || (!timeUp && announceInFlight(t)))
        return;
    const bool still = !t.removing && t.pauseWhen && t.pauseWhen(t);
    t.pauseByMs = -1;
    t.pauseWhen = {};
    if (still) {
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "paused" << (timeUp ? "(a tracker did not answer in 10 s)" : "after its trackers answered");
        t.h.unset_flags(lt::torrent_flags::auto_managed);
        t.h.pause();
        t.resumeDirty = true;
    } else if (t.stoppedFor == Torrent::Stopped::SeedLimit || t.stoppedFor == Torrent::Stopped::SeedingOff) {
        t.stoppedFor = Torrent::Stopped::No;   // [btfix11-618] it runs on
    }
    t.h.set_upload_limit(0);
    t.h.set_download_limit(0);
    t.resumeDirty = true;   // the hold is not saved
}

std::vector<std::int64_t> Worker::completeUnwanted(const Torrent &t) const
{
    std::vector<std::int64_t> fp;
    if (!t.inSession || !t.ti)
        return fp;
    const lt::file_storage &fs = t.ti->layout();
    bool any = false;
    for (std::size_t i = 0; i < t.filePrio.size() && int(i) < fs.num_files() && !any; ++i)
        any = t.filePrio[i] == lt::dont_download && !fs.pad_file_at(lt::file_index_t(int(i))) && fs.file_size(lt::file_index_t(int(i))) > 0;
    if (any)
        t.h.file_progress(fp, lt::torrent_handle::piece_granularity);
    return fp;
}

// [btfix11-618] stopped because a file of it is unshared (or held because one may be): the notes of the files it shared
// follow the files where they are now, whatever changed their paths (a rename, Change Destination, one of them cut by a
// stop and ended at the start, a free name). A note is only dropped for a file the torrent does not offer any more (unticked
// and not whole). One of a path that no file of it has and that cannot be told to be one of its files (a record of 6.17
// moved before its first check) stays: in the answer, it stays stopped until every file it offers is in the shared list
// a file renamed by OctoMX a moment ago: its old name while the list has only that one (the library follows the rename after
// the session). A list with the new name ends that (checkSharing)
QString Worker::listedAs(const Torrent &t, const QString &path) const
{
    const auto it = t.sharedBefore.constFind(path);
    if (it == t.sharedBefore.cend() || m_sharedPaths.contains(path) || m_heldPaths.contains(path) || m_unsurePaths.contains(path))
        return path;
    return it.value();
}

// OctoMX renamed or moved file `index`: the note of a shared file follows it (a list from before that has its old path:
// listedAs); a later list with neither path is one the user unshared it in
void Worker::shareNoteFollows(Torrent &t, int index)
{
    const QString was = t.rec.sharedAt.value(index);
    if (was.isEmpty() || !t.rec.sharedFiles.contains(was) || !t.ti || index < 0 || index >= t.ti->num_files())
        return;
    const QString now = canonicalFile(QDir(QString::fromStdString(t.st.save_path)).filePath(cleanRel(filePathOf(t.ti->layout(), t.rec.names, index))));
    if (now == was)
        return;
    t.rec.sharedFiles[t.rec.sharedFiles.indexOf(was)] = now;
    t.rec.sharedAt.insert(index, now);
    if (!t.rec.notShared)
        t.sharedBefore.insert(now, t.sharedBefore.value(was, was));
}

QSet<QString> Worker::followShared(Torrent &t, const QString &save, const QStringList &current, bool *dirty)
{
    QSet<QString> lost;
    const lt::file_storage &fs = t.ti->layout();
    const auto pathOf = [&](int i) { return canonicalFile(QDir(save).filePath(filePathOf(fs, t.rec.names, i))); };
    QStringList notes;
    QSet<QString> all;   // every file's path, asked for once and only when a note is not one of `current`
    for (const QString &p : std::as_const(t.rec.sharedFiles)) {
        QString now = p;
        const int index = t.rec.sharedAt.key(p, -1);
        if (index >= 0 && index < fs.num_files())
            now = pathOf(index);
        if (!current.contains(now)) {
            if (all.isEmpty())
                for (int i = 0; i < fs.num_files(); ++i)
                    if (!fs.pad_file_at(lt::file_index_t(i)))
                        all.insert(pathOf(i));
            if (all.contains(now))
                continue;   // not offered any more
            lost.insert(now);
        }
        if (now != p)
            qCInfo(lcBt) << "torrent" << t.id.left(8) << "file" << index << "is not shared, also at its new place:" << userText(QFileInfo(now).fileName());
        if (!notes.contains(now))
            notes << now;
    }
    if (notes != t.rec.sharedFiles) {
        t.rec.sharedFiles = notes;
        *dirty = true;
    }
    return lost;
}

void Worker::checkSharing(Torrent &t)
{
    if (!m_haveSharing || t.sharingChecked || !t.inSession || t.removing || !t.ti || !t.haveStatus)
        return;
    t.sharingChecked = true;
    if (!t.rec.seededPath.isEmpty()) {   // [iss-47] B6
        holdUnsure(t, m_unsurePaths.contains(t.rec.seededPath) && !t.rec.notShared);   // [i77c-618]
        if (!t.unsureHold)
            checkOfflineSeed(t);
        return;
    }
    const QString save = qs(t.st.save_path);
    const lt::file_storage &fs = t.ti->layout();
    const bool wasNotShared = t.rec.notShared;   // [btfix11-618]
    t.sharedBefore.removeIf([this](const auto &e) { return m_sharedPaths.contains(e.key()) || m_heldPaths.contains(e.key()); });
    QStringList current;
    QList<int> currentIndex;   // [btfix10-618] the torrent's file of each of them
    QString offFile;   // [net-611] G4 a wanted file with bytes in a folder switched off for BitTorrent
    // [mine-614b] and a file it does not want but has whole (every piece that touches it): libtorrent serves the pieces
    // it has whatever the priority, so such a file is one of the files it offers ("if you don't want to seed, you
    // unshare": unsharing it stops the torrent as for a wanted one)
    const std::vector<std::int64_t> whole = completeUnwanted(t);
    for (int i = 0; i < fs.num_files(); ++i) {
        const lt::file_index_t fi(i);
        if (fs.pad_file_at(fi))
            continue;
        if (std::size_t(i) < t.filePrio.size() && t.filePrio[std::size_t(i)] == lt::dont_download
            && !(fs.file_size(fi) > 0 && std::size_t(i) < whole.size() && whole[std::size_t(i)] >= fs.file_size(fi)))
            continue;
        current << canonicalFile(QDir(save).filePath(filePathOf(fs, t.rec.names, i)));   // [iss-12]
        currentIndex << i;   // [btfix10-618]
        if (offFile.isEmpty() && fs.file_size(fi) > 0 && offByFolder(current.constLast()))
            offFile = current.constLast();
    }
    bool dirty = false;
    QSet<QString> lost;   // [btfix11-618] notes of files that cannot be told to be one of its files now
    if (t.rec.notShared || t.unsureHold)
        lost = followShared(t, save, current, &dirty);
    for (int i = int(t.rec.sharedFiles.size()) - 1; i >= 0; --i)   // moved or unwanted since: not this torrent's any more
        if (!current.contains(t.rec.sharedFiles.at(i)) && !lost.contains(t.rec.sharedFiles.at(i))) {
            t.rec.sharedFiles.removeAt(i);
            dirty = true;
        }
    if ((t.st.is_finished || t.st.is_seeding) && !(t.wantsMore && !t.rec.noRow))   // [mine-614] a status from before
        for (const QString &p : std::as_const(current))
            if (m_sharedPaths.contains(p) && !t.rec.sharedFiles.contains(p)) {
                t.rec.sharedFiles << p;
                dirty = true;
            }
    // [btfix11-618] "shared again" needs the list to say so: with a note that is none of its files, every file it offers
    if (!lost.isEmpty()
        && std::all_of(current.cbegin(), current.cend(), [this](const QString &p) { return m_sharedPaths.contains(p) || m_heldPaths.contains(p); })) {
        t.rec.sharedFiles.removeIf([&](const QString &p) { return lost.contains(p); });
        lost.clear();
        dirty = true;
    }
    QMap<int, QString> at;
    for (int k = 0; k < int(current.size()); ++k)
        if (t.rec.sharedFiles.contains(current.at(k)))
            at.insert(currentIndex.at(k), current.at(k));
    if (at != t.rec.sharedAt) {
        t.rec.sharedAt = at;
        dirty = true;
    }
    // [mine-614b] a file out of the list because a download of OctoMX holds it (the library's busy files: it may write
    // into it, a Verify, a drop, the moments after it completed) is not unshared: the user did not take it out
    QString gone;
    bool unsure = false;   // [i77c-618] a file of it that may have left the list (m_unsurePaths)
    // [btfix10-618] (7) a file gone from the disk is not one the user unshared: a finished torrent held because its files
    // are not all there (uploadHold, notWhole: its check found that file's pieces missing) goes on seeding the pieces it
    // has of the files that are there and shared (upload only, nothing fetched). A file the user unshared (or whose
    // folder is unshared, or switched off for BitTorrent) is still there and still stops it; one the torrent still
    // claims whole (deleted while it runs) stops it as before
    std::vector<std::int64_t> progress;
    const auto goneFromDisk = [&](const QString &p) {
        if (!t.uploadHold || !t.notWhole || t.rec.noRow)
            return false;
        const int index = currentIndex.value(current.indexOf(p), -1);
        if (index < 0 || QFileInfo::exists(p))
            return false;
        if (progress.empty())
            t.h.file_progress(progress, lt::torrent_handle::piece_granularity);
        return std::size_t(index) < progress.size() && progress[std::size_t(index)] < fs.file_size(lt::file_index_t(index));
    };
    for (const QString &p : std::as_const(t.rec.sharedFiles))
        if (const QString q = listedAs(t, p); lost.contains(p) || (!m_sharedPaths.contains(q) && !m_heldPaths.contains(q))) {
            if (m_unsurePaths.contains(q)) {
                unsure = true;
                continue;
            }
            if (goneFromDisk(p))
                continue;
            gone = p;
            break;
        }
    // [mine-614] [mine-614b] with its row and a file made wanted that it does not have (Select Files... on a finished
    // row, or the torrent that seeded without its row taken back with a new file) it downloads: the files it shared
    // are held for that download (busy: m_heldPaths), which never stops it (before, it was paused for good, "no longer
    // shared", and the download never came). What it shared stays noted, and a file of them the user unshares
    // meanwhile (out of the list and not held) stops it at once, as when it is finished; shared again, it goes on
    if (t.rec.noRow) {   // [seed-611] without a row: every file it covers, a file never in the list is not shared
        unsure = false;
        gone = rowlessUnshared(t, &unsure);
    }
    // [net-611] G4 complete, it is held like a finished one whether its file was ever in the list or not (a download
    // that completes in such a folder); while it downloads it gives and takes as before
    if (gone.isEmpty() && !offFile.isEmpty() && (t.st.is_finished || t.st.is_seeding) && !(t.wantsMore && !t.rec.noRow))
        gone = offFile;
    // [i77c-618] nothing surely unshared, a file that may be: held as it is (not served, nothing stopped or ended) until
    // the list is taken; then it runs as before or stops as the list says
    if (gone.isEmpty() && unsure) {
        holdUnsure(t, !t.rec.notShared);
        if (dirty)
            persistRecord(t);
        return;
    }
    const bool ranBefore = t.unsureHold && t.unsureRan;
    holdUnsure(t, false, gone.isEmpty());   // stopped below: not run for a moment
    if (gone.isEmpty() || gone == QLatin1String("?"))   // [seed-611] the file that keeps it from seeding
        m_unsharedFile.remove(t.id);
    else
        m_unsharedFile.insert(t.id, gone);
    if (!gone.isEmpty() && !t.rec.notShared) {
        t.rec.notShared = true;
        t.sharedBefore.clear();   // [btfix11-618] shared again only under its name now
        dirty = true;
        // [mine-614b] a download that runs: it runs again when the file is shared again (not by the seeding settings)
        t.sharePausedRun = !t.rec.noRow && (t.wantsMore || !reallyFinished(t)) && (!(t.st.flags & lt::torrent_flags::paused) || ranBefore);
        const bool off = offByFolder(gone);   // [net-611] G4
        qCInfo(lcBt) << "not seeding" << t.id << "any more:" << userText(QFileInfo(gone).fileName())
                     << (off ? "is in a folder switched off for BitTorrent" : "is no longer shared");
        endUploads(t.id, off ? MX_TT("Stopped: its folder is switched off for this network") : MX_TT("Stopped: the file is no longer shared"));
        pauseTellingTrackers(t, [](const Torrent &x) { return x.rec.notShared; });   // [seed-611]
        t.resumeDirty = true;
    } else if (!gone.isEmpty() && t.rec.notShared && m_heldKnown && !t.rec.noRow && t.rec.seededPath.isEmpty() && t.haveStatus
               && !t.pauseAfterCheck   // [btfix11-618] (a check only, paused at its end)
               && !reallyFinished(t) && !(t.h.flags() & lt::torrent_flags::paused)) {   // its flags now, not the last status
        // [mine-614b] its row ran it again before the plugin could say what a download holds (at a start): stopped again
        t.sharePausedRun = true;
        qCInfo(lcBt) << "torrent" << t.id << "paused again:" << userText(QFileInfo(gone).fileName()) << "is still not shared";
        endUploads(t.id, MX_TT("Stopped: the file is no longer shared"));
        pauseTellingTrackers(t, [](const Torrent &x) { return x.rec.notShared; });   // [seed-611]
        t.resumeDirty = true;
    } else if (!gone.isEmpty() && t.rec.notShared && !t.wantsMore && !t.pauseAfterCheck && t.pauseByMs < 0 && reallyFinished(t)
               && (!(t.h.flags() & lt::torrent_flags::paused) || (t.h.flags() & lt::torrent_flags::auto_managed))) {
        // [btfix11-618] a finished one found running although it is unshared (its row ran it before its first status)
        qCInfo(lcBt) << "torrent" << t.id << "is finished and was found running although it is not shared:"
                     << userText(QFileInfo(gone).fileName()) << "- stopped again";
        endUploads(t.id, MX_TT("Stopped: the file is no longer shared"));
        pauseTellingTrackers(t, [](const Torrent &x) { return x.rec.notShared; });
        t.resumeDirty = true;
    } else if (gone.isEmpty() && t.rec.notShared) {
        t.rec.notShared = false;
        dirty = true;
        if (t.sharePausedRun && !reallyFinished(t)) {   // [mine-614b] the download it stopped goes on (not paused since)
            qCInfo(lcBt) << "torrent" << t.id << "downloads again: its files are shared again";
            runAgain(t, "the shared list");
            t.resumeDirty = true;
        } else if (m_cfg.seedCompleted && !t.rec.seedLimitReached && !t.rec.seedPaused) {   // [iss-5] nor one the user paused
            qCInfo(lcBt) << "seeding" << t.id << "again: its files are shared again";
            // [btfix11-618] the setting, the limits and the user's pause of its seeding (seedPaused) allow it now, asked above. A
            // finished one marked Paused was stopped at its end because seeding was off (the engine pauses it): as in 6.17
            if (t.stoppedFor != Torrent::Stopped::Paused || reallyFinished(t))
                t.stoppedFor = Torrent::Stopped::No;
            runAgain(t, "the shared list");
            t.resumeDirty = true;
        }
        t.sharePausedRun = false;
    }
    if (dirty)
        persistRecord(t);
    if (t.rec.notShared != wasNotShared)   // [btfix11-618] one paused already tells no change of its own: its row says why now
        refreshSoon(t.id);
}

// [i77c-618] a torrent with a file that may have left the list is paused by the program (nothing of it is served) and
// runs again as before when the list no longer says so; runAgainAfter false: the caller stops it (the list unshared it)
void Worker::holdUnsure(Torrent &t, bool hold, bool runAgainAfter)
{
    if (hold == t.unsureHold || !t.inSession)
        return;
    if (hold) {
        const lt::torrent_flags_t f = t.h.flags();
        t.unsureRan = !(f & lt::torrent_flags::paused);
        t.unsureAuto = bool(f & lt::torrent_flags::auto_managed);
        if (t.pauseAfterCheck) {   // [btfix11-618] it runs for its check only (paused by the user): so it goes on after the hold
            t.unsureCheck = true;
            t.unsureRan = t.unsureAuto = false;
        }
        t.unsureHold = true;
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "held: a file of it may have left the shared list, the disk's answer decides";
        t.h.unset_flags(lt::torrent_flags::auto_managed);
        t.h.pause();
        return;
    }
    t.unsureHold = false;
    const bool ran = std::exchange(t.unsureRan, false), wasAuto = std::exchange(t.unsureAuto, false);
    qCInfo(lcBt) << "torrent" << t.id.left(8) << "no longer held: the shared list is taken" << (runAgainAfter ? "" : "(it is stopped)");
    // [btfix11-618] (M) a check that runs now (Verify File resumed it for the check while held) does not pause it at its
    // end when it runs or is queued again now: what it was before the hold (or what its row asked meanwhile) wins
    if (runAgainAfter && (ran || wasAuto))
        t.pauseAfterCheck = false;
    const bool check = std::exchange(t.unsureCheck, false);
    if (runAgainAfter && ran)
        runAgain(t, "the end of its hold for the shared list");
    else if (runAgainAfter && wasAuto)
        giveAuto(t, "the end of its hold for the shared list");   // [ghost-618] r3 (not while the guard holds it); [btaway-618] round 8 (nor while held upload-only)
    if (runAgainAfter && !ran && !wasAuto && check && t.pauseAfterCheck)
        runNow(t, "a check", Ask::Check);   // the rest of its check, then paused as before
    t.resumeDirty = true;   // the hold is not saved
    refreshSoon(t.id);      // shown as it is now (stopped while paused already: libtorrent tells no change)
}

// [iss-47] B6 a shared file seeded as a torrent is in the list, or the plugin removes its torrent, unless its folder is
// offline (the plugin says which): then it is kept, paused (notShared, saved: also after a restart) until the file is
// in the list again. Its pieces are known from before; one libtorrent lost meanwhile (it checked the missing file) is
// checked again
void Worker::checkOfflineSeed(Torrent &t)
{
    const bool listed = !m_offlineSeeds.contains(t.id);
    if (!listed && !t.rec.notShared) {
        t.rec.notShared = true;
        qCInfo(lcBt) << "library seed" << t.id << "paused: its folder is offline";
        endUploads(t.id, MX_TT("Stopped: the file is no longer shared"));
        pauseTellingTrackers(t, [](const Torrent &x) { return x.rec.notShared; });   // [seed-611]
        t.resumeDirty = true;
        persistRecord(t);
    } else if (listed && t.rec.notShared) {
        t.rec.notShared = false;
        persistRecord(t);
        if (t.rec.seedPaused)
            return;
        const bool whole = t.st.is_seeding || (t.ti && t.st.num_pieces >= t.ti->num_pieces());
        qCInfo(lcBt) << "library seed" << t.id << "seeds again: its folder is back" << (whole ? "" : "(checked again)");
        t.h.clear_error();
        if (!whole) {
            bookForgetWritten(t);   // [i77-618] its pieces are counted again
            t.h.force_recheck();
        }
        runAgain(t, "its folder that is back");
        t.resumeDirty = true;
    }
}

// [iss-47] audit point 4 ---------------------------------------------------------------- traces
void Worker::noteTrace(Torrent &t)
{
    t.traceSaved = false;
    t.traceTold = false;
}

// written with the record: every 5 minutes (a library of 1,200 seeds is announced on the DHT about once in 15 minutes
// each), and all of them when the session goes offline
void Worker::saveTraces(bool all)
{
    m_tracesSavedMs = m_clock.elapsed();
    int n = 0;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (t.traceSaved || t.removing)
            continue;
        t.traceSaved = true;
        persistRecord(t);
        ++n;
    }
    if (n > 0 && all)
        qCInfo(lcBt) << "traces saved of" << n << "torrents";
}

void Worker::tellTraces()
{
    QHash<QString, TorrentTrace> changed;
    QHash<QString, quint64> gens;   // [readd-617]
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (t.traceTold || t.removing)
            continue;
        t.traceTold = true;
        changed.insert(kv.first, t.rec.trace);
        gens.insert(kv.first, t.gen);
    }
    if (!changed.isEmpty())
        post([sink = m_sink, changed, gens] {
            QHash<QString, TorrentTrace> now;
            for (auto it = changed.cbegin(); it != changed.cend(); ++it)
                if (sink->wCurrent(it.key(), gens.value(it.key())))
                    now.insert(it.key(), it.value());
            if (!now.isEmpty())
                sink->wTraces(now);
        });
}

// [readd-617] the facade's commands come in its order: one for an add that waits as the readd of the add here (whose
// removal waits for a rename or a drop) is that add's, it runs once that add is here (removeTorrent); before, a request
// was answered by the add here and its answer dropped as stale (the caller waited for ever), and a change went to it
void Worker::injectNotNow(const QString &id, int piece)
{
    post([sink = m_sink, id, piece] { sink->wPieces(id, {}, {piece}); });
}

// [readd-617] r3: they wait as long as the rename or drop step of the add before runs. A command with data of its own
// (inject: a piece) is not kept: it is told failed at once (ifWaiting), as for any torrent that is not in libtorrent;
// the others carry piece numbers at most, and at most kReaddOpsMax are kept (a step that takes minutes while the engine
// gives a command a second keeps a few hundred); one more is dropped (logged once)
// A command for an add that is being removed is not run: it is of a download that went, and libtorrent may have destroyed
// the torrent already (its handle then throws, before an uncaught exception that ended the program). No exception of a
// command leaves the worker's event loop
void Worker::forAdd(const QString &id, quint64 gen, std::function<void()> op, std::function<void()> ifWaiting)
{
    Torrent *t = find(id);
    if (t && t->gen != gen && t->readd && t->readd->gen == gen) {
        if (ifWaiting) {
            ifWaiting();
        } else if (t->readdOps.size() < kReaddOpsMax) {
            t->readdOps.push_back(std::move(op));
        } else if (t->readdOps.size() == kReaddOpsMax) {
            t->readdOps.push_back([] {});   // the mark that it was logged
            qCWarning(lcBt) << "torrent" << id.left(8) << "more than" << int(kReaddOpsMax) << "commands for its add since: those are dropped";
        }
        return;
    }
    // [readd-617] r4: nor for the one leaving at the start (no row: the facade sends no command for an id it does not
    // have, and none has that add; the guard for one that would)
    if (t && (t->removing || t->gen == kLeavingAtStart)) {
        qCDebug(lcBt) << "torrent" << id.left(8) << "a command for an add that is being removed is not run";
        return;
    }
    try {
        op();
    } catch (const lt::system_error &e) {   // [readd-617] r4: libtorrent's (an invalid handle); anything else ends the program
        qCWarning(lcBt) << "torrent" << id.left(8) << "a command failed:" << e.what();
    }
}

void Worker::removeTorrent(const QString &id, bool deleteFiles, bool quiet, quint64 gen)
{
    cancelProof(id);   // [btaway-618] round 8: not decided; nothing of it is added
    Torrent *t = find(id);
    if (!t && m_libPendingIds.remove(id)) {   // [iss-9] a library seed still to come: it never will
        if (m_seedUploads.remove(id))
            m_seedUploadsDirty = true;
        deletePersisted(id);
        post([sink = m_sink, id] { sink->wTorrentRemoved(id, 0); });
        return;
    }
    if (!t)
        return;
    if (gen != kAnyAdd && t->gen != gen) {   // [readd-617] not the add here: the one that waits for its removal, or gone
        if (t->readd && t->readd->gen == gen) {   // told right after the one here (it has its files open in libtorrent)
            t->readd.reset();
            t->readdOps.clear();
            t->goneAfter << gen;
        }
        return;
    }
    m_judges.remove(id);   // [btaway-618] review r6 re-check: its answer is of no use any more (a later add of the id takes its own)
    if (t->taking && deleteFiles) {   // [btaway-618] review r6: the files in the folder taken are not judged: none is the torrent's yet
        qCWarning(lcBt) << "torrent" << id.left(8) << "is removed while the files in the folder it was taken in are judged: nothing there is deleted";
        deleteFiles = false;
    }
    if (t->swap.step == Torrent::Swap::Removing) {   // [frag-611] D4: libtorrent is taking it out for the drop: after the put back
        t->putBackOps.push_back([this, id, deleteFiles, quiet] { removeTorrent(id, deleteFiles, quiet); });
        // [readd-617] r4: written down as for a rename: a stop meanwhile takes the drop up at the next start and removes it
        t->rec.afterRename |= Record::kAfterRemove | (deleteFiles ? Record::kAfterDeleteFiles : 0) | (quiet ? Record::kAfterQuiet : 0);
        persistRecord(*t);
        quietToLeave(*t, nullptr);   // [readd-617] r5 (F4): it comes back into libtorrent only to leave (swapRemoved)
        return;
    }
    if (t->swap.step != Torrent::Swap::None || !t->rec.drop.isEmpty())   // [frag-611] D4: its files under their names first, the drop ends here
        swapForRemoval(*t, deleteFiles);
    if (t->renamePending) {   // [iss-12] the rest of a cut rename comes first (pendingOps run in order)
        t->pendingOps.push_back([this, id, deleteFiles, quiet] { removeTorrent(id, deleteFiles, quiet); });
        t->rec.afterRename |= Record::kAfterRemove | (deleteFiles ? Record::kAfterDeleteFiles : 0) | (quiet ? Record::kAfterQuiet : 0);
        persistRecord(*t);
        quietToLeave(*t, nullptr);   // [readd-617] r5 (F4)
        return;
    }
    if (afterRename(t, [this, id, deleteFiles, quiet] { removeTorrent(id, deleteFiles, quiet); })) {   // [iss-12] then, under the new names
        t->rec.afterRename |= Record::kAfterRemove | (deleteFiles ? Record::kAfterDeleteFiles : 0) | (quiet ? Record::kAfterQuiet : 0);
        persistRecord(*t);   // a stop before the rename ends does not lose it
        quietToLeave(*t, nullptr);   // [readd-617] r5 (F4): the rename goes on paused, the end of it does not run it again
        return;
    }
    if (t->leavingOnly && testHold("leave", id, t->h))   // [readd-617] r5 tests: MX_TEST_READD_HOLD=leave, its step is done
        return;
    t->removing = true;
    bookDrop(id);   // [i77-618] nothing proven by it from now on (the delete takes its word as it left: leftWord)
    t->quiet = quiet;
    t->deleteFiles = deleteFiles;
    const bool readdFollows = bool(t->readd);
    // [readd-617] the id was added again while this removal waited: that add follows now (the one here goes to m_leaving),
    // and the commands given to it meanwhile (forAdd)
    const auto readdAfter = qScopeGuard([this, readd = std::exchange(t->readd, nullptr), ops = std::exchange(t->readdOps, {})] {
        if (!readd)
            return;
        crashSeam(2);   // the record of the one here (its removal written down) is not yet the add's
        addTorrent(*readd);
        crashSeam(3);
        for (const auto &op : ops)
            op();
    });
    // [readd-617] r5 (F1-F3): the names its files are left under, for the add that follows (now or in a later session),
    // on the disk before its record goes; not for an id no row has (the start's torrentsWithRows)
    const bool noted = !deleteFiles && (readdFollows || (t->gen == kLeavingAtStart && (!m_rowsKnown || m_rowIds.contains(id)))) && writeLeftNames(*t);
    if (noted)
        crashSeam(4);   // the note written, the record not yet gone (the next start removes it again: the note is written again)
    leaveNamesWait(*t);   // [iss-12]
    if (m_seedUploads.remove(id))   // [lt-1] whoever is told of the removal keeps the count
        m_seedUploadsDirty = true;
    if (std::exchange(t->saveAfterFlush, false) && m_resumePending > 0)
        --m_resumePending;
    if (readdFollows) {
        // [readd-617] r4: the add that follows writes its record over this one (persistAdd): a stop at any moment leaves
        // this record (its removal written down: the next start removes it, and the add comes again) or the add's, never
        // none. Its resume data goes first (never the one of this add under the add's record). [readd-617] r8: checked, and
        // checked again by the add (persistAdd: one that stays is named in the add's record as not its own)
        removeFileChecked(resumeFile(m_dataDir, id));
        deletePersisted(id, true);
    } else {
        deletePersisted(id, false, noted);
        if (noted)
            crashSeam(5);   // [readd-617] r5: the record gone, the note there (the row's add takes it in a later session)
    }
    for (auto it = m_up.begin(); it != m_up.end();) {
        if (it->second.info.hashes.btih.toHex() == id.toLatin1()) {
            const QString uid = it->second.info.id;
            post([sink = m_sink, uid] { sink->wUploads({}, {uid}); });
            it = m_up.erase(it);
        } else {
            ++it;
        }
    }
    m_upMem.torrentGone(id);
    if (t->later) {   // [i2p-1] waiting to start (see releaseTorrent()): it never was in this session
        const auto atp = std::exchange(t->later, nullptr);
        if (deleteFiles && m_ses) {   // its files go when its add alert comes; it never runs meanwhile
            atp->flags = (atp->flags | lt::torrent_flags::paused) & ~lt::torrent_flags::auto_managed;
            atp->trackers.clear();
            atp->url_seeds.clear();
            atp->dht_nodes.clear();
            atp->peers.clear();
            t->behindProbe = false;
            if (stillLeaving(id)) {   // [readd-617] to libtorrent (for its files) once the earlier add has left (leavingNext())
                t->later = atp;
                t->afterLeaving = false;
                leave(*t);
                return;
            }
            sessionAdd(*t, std::move(*atp), false);   // [probe-604] behind a fetch of its file list: after it
        } else if (stillLeaving(id)) {
            // [readd-617] never in libtorrent, but the add before it still is (its files open): told after it (leavingNext())
            t->neverIn = true;
            leave(*t);
        } else {
            tellRemoved(*t);
            m_t.erase(id);
            bookDrop(id);   // [i77-618]
        }
        return;
    }
    if (t->inSession && quiet)
        t->h.replace_trackers({});   // [i2p-1] nobody is told that it stopped
    if (t->inSession && t->wantWord)
        takeLeftWord(*t);   // [own2-612]
    if (t->inSession) {
        const lt::remove_flags_t how = removeHow(*t);
        t->deleting = bool(how);   // [readd-617]
        testKeep(t->h);
        m_ses->remove_torrent(t->h, how);
    }
    // else: removed when its add_torrent_alert arrives
    applyStreamPeers();   // [str-1]
}

// [str-1] A stream torrent fetches only the pieces a player reads: between two reads it is
// "finished" for libtorrent, which then closes its connections to seeds as redundant; reconnecting
// to the same seed waits for min_reconnect_time (60 s) and its next unchoke round, so a seek would
// stall that long. While a stream torrent exists those idle connections are kept.
// [iss-12] So too while a torrent is held with its metadata until the names of its files are decided (namesHeld:
// every file at priority 0, libtorrent takes it for finished). Not before its metadata: a magnet link that never gets
// it changes nothing. The seeds libtorrent drops the moment the metadata arrives come back at once (NamesWait)
// [rare-604] So too while a torrent has pieces reserved for other networks: when every piece it still misses is
// reserved, libtorrent takes it for finished and closed its seeds, and a finished torrent never dials a seed; given
// back, the pieces waited at least 60 s for the seed (one source that went silent held them again and again)
// [frag-611] And while a torrent is held for its names, or has them and libtorrent has not applied its priorities yet
// (namesWaitEnds), finished torrents dial nobody (seeding_outgoing_connections): a held torrent dialled a source that is
// no seed about once a second, the source closed it as upload-only each time, and libtorrent's two fast reconnects
// (NamesWait) were spent before the torrent could download: the next dial came 60 s later. Seeding torrents keep their
// connections and take incoming ones meanwhile
void Worker::applyStreamPeers()
{
    if (!m_ses)
        return;
    bool any = false, held = false;
    for (const auto &kv : m_t) {
        const Torrent &o = kv.second;
        if (o.removing)
            continue;
        if ((o.streamOn && o.streamRestrict) || o.namesHeld || !o.reserved.empty())   // [rare-604]
            any = true;
        if (o.namesHeld || o.leaveWaitAtDownloading)   // [frag-611]
            held = true;
    }
    if (held != m_heldDialsOff) {   // [frag-611]
        m_heldDialsOff = held;
        lt::settings_pack p;
        p.set_bool(lt::settings_pack::seeding_outgoing_connections, !held);
        m_ses->apply_settings(std::move(p));
        qCInfo(lcBt) << (held ? "torrents that wait for their names: finished torrents dial no peer"
                              : "no torrent waits for its names: finished torrents dial peers again");
    }
    if (any == m_streamPeersKept)
        return;
    m_streamPeersKept = any;
    lt::settings_pack p;
    p.set_bool(lt::settings_pack::close_redundant_connections, !any);
    m_ses->apply_settings(std::move(p));
    qCInfo(lcBt) << (any ? "streams or torrents that wait for their names or for pieces from other networks: idle connections to seeds are kept"
                         : "no stream and no torrent that waits for its names or for pieces from other networks: redundant connections are closed again");
}

void Worker::pauseTorrent(const QString &id)
{
    Torrent *t = find(id);
    // [crashlie-618] r2: one not in the session yet (held for its folder, waiting for its names): added paused (the pause
    // below runs only after its add: for a moment it would run, a finished one that awaits its check seeding unchecked data)
    if (t && !t->inSession && !t->removing && t->later) {
        t->later->flags = (t->later->flags | lt::torrent_flags::paused) & ~lt::torrent_flags::auto_managed;
        forgetRuns(*t);   // [btfix11-618] found whole after its add it stays paused (a resume meanwhile gives it back: heldAsked)
    }
    // [btfix11-618] a resume while it waits for its folder is not queued (heldAsked): it takes this pause back (pausesTaken),
    // else the queue paused it once it was added. Any other resume is in the queue too, and the last one asked wins
    if (t && !t->inSession && !t->removing) {
        t->stoppedFor = Torrent::Stopped::Paused;
        t->pendingOps.push_back([this, id, taken = t->pausesTaken] {
            if (Torrent *u = find(id); u && u->pausesTaken == taken)
                pauseTorrent(id);
        });
        return;
    }
    if (afterRename(t, [this, id] { pauseTorrent(id); })) {   // [iss-12] once its files are under their new names
        t->rec.heldRun = 3;   // written down: a stop meanwhile does not lose it
        persistRecord(*t);
        return;
    }
    if (t)
        t->checkAsked = false;   // [btaway-618] round 8d: paused (keepChanged: "not repairing"): a check that may repair is spent
    if (!t || !t->inSession)
        return;
    t->sharePausedRun = false;   // [mine-614b] paused by the user (or the engine): sharing again does not run it
    t->stoppedFor = Torrent::Stopped::Paused;
    forgetRuns(*t);   // [btfix11-618] no hold let go later runs it
    if (t->namesHeld || (!t->rec.namesDecided && t->rec.seededPath.isEmpty())) {   // [iss-12] its resume data waits: the record keeps it
        t->rec.namesRun = 3;
        persistRecord(*t);
    }
    t->h.unset_flags(lt::torrent_flags::auto_managed);
    t->h.pause();
    t->resumeDirty = true;
    settleSoon(*t);   // [frag-611]
}

void Worker::resumeTorrent(const QString &id)
{
    Torrent *t = find(id);
    if (heldAsked(t, false))   // [btaway-618] round 8: never queued for ever behind its folder
        return;
    if (defer(t, [this, id] { resumeTorrent(id); }))
        return;
    if (afterRename(t, [this, id] { resumeTorrent(id); })) {   // [iss-12] once its files are under their new names
        t->rec.heldRun = 2;   // written down: a stop meanwhile does not lose it
        persistRecord(*t);
        return;
    }
    if (!t || !t->inSession)
        return;
    t->stoppedFor = Torrent::Stopped::No;   // [btfix11-618] somebody asks for it
    if (t->cut && t->cut->waiting) {   // [net-611] a cut move waits for the drive it left: it would write elsewhere
        qCInfo(lcBt) << "torrent" << id.left(8) << "stays paused: a move a stop cut waits for the drive it left";
        return;
    }
    if (t->namesHeld || (!t->rec.namesDecided && t->rec.seededPath.isEmpty())) {   // [iss-12] see pauseTorrent()
        t->rec.namesRun = 2;
        persistRecord(*t);
    }
    if (t->naming == -1) {   // [iss-12] its names step failed: Resume tries it again now
        t->namingTries = 0;
        retryNames(id, true);
        t = find(id);
        if (!t)
            return;
    }
    // [mine-614b] a download its row runs again that a file the user unshared stopped (see checkSharing): it stays
    // stopped (it would offer that file's pieces) and goes on when the file is shared again. Also before its first
    // status (at a start): a finished one shared again follows the seeding settings as before (checkSharing). Only when
    // the plugin can tell a file a download holds from one the user unshared (it has the library): without it, a file
    // held for a repair looks unshared, and the row's resume goes on as before
    if (m_heldKnown && t->rec.notShared && !t->rec.noRow && t->rec.seededPath.isEmpty() && !(t->haveStatus && reallyFinished(*t))) {
        t->sharePausedRun = true;
        qCInfo(lcBt) << "torrent" << id.left(8) << "stays paused: a file of it is no longer shared; it downloads again when it is";
        return;
    }
    if (t->rec.notShared)   // [mine-614b] looked at again with the next list (the plugin may not have said yet what it holds)
        t->sharingChecked = false;
    t->h.clear_error();
    // [part-612] Resume after the repairs ran out: the priorities wanted are given again (and repaired again)
    if (std::exchange(t->partPadTries, 0) >= 3 && !t->filePrio.empty() && t->h.get_file_priorities() != t->filePrio)
        t->h.prioritize_files(t->filePrio);
    // [ver-1] wanted to run now: not paused again after a check. [btfix11-618] (M) not while it is held for the shared list
    // (runAgain only notes the run then): paused when its check ends, as the hold wants; the hold's end runs it (holdUnsure)
    if (!t->unsureHold)
        t->pauseAfterCheck = false;
    t->unsureCheck = false;   // the hold's end runs it for good
    t->askedOver = t->rec.notShared;
    if (t->pauseByMs >= 0 && !t->rec.notShared)   // [seed-611] nor when its trackers have answered (pauseWaited())
        t->pauseWhen = {};
    if (std::exchange(t->rec.seedPaused, false))   // [iss-5] it runs again (a damaged one fetches what it lost)
        persistRecord(*t);
    // [btaway-618] the one place the hold of a torrent that may not fetch by itself ends at the engine's word: its row runs
    // it (review item 5: a record read anew; [crashlie-618] r2m: a check asked with RecheckNothingFetched that did not find
    // every wanted piece: the repair's resume). [ghost-618] r5 while the guard holds it too, upload mode stays: the guard's
    // release lifts it (endUploadHold)
    if (t->uploadHold && t->rec.seededPath.isEmpty())
        letFetch(*t, "its row runs it");
    noteRunsOpenly(*t);
    runAgain(*t, "a resume", Ask::Asked);
    t->resumeDirty = true;
}

// [bt-defaults] issue #46: a shared file offered as a torrent (bt/seedLibrary) is not auto-managed. In libtorrent's
// queue it counted against active_limit (500 torrents running, whatever Active seeds says) like every seed: with
// 1,176 shared files and 26 own torrents about 700 were always queued, a queued torrent refuses every peer and
// announces nothing, and which ones ran was chosen by libtorrent's seed rank, which cannot see who wants a queued
// one (measured: 19 of 34 shared files that peers asked for never ran in 40 minutes). Running costs no thread
// and next to no memory (all 1,202 running: 59 MiB, as with 500). The user's own torrents stay in the queue
// (Active seeds and Active downloads), now without 1,176 others in it
void Worker::runAgain(Torrent &t, const char *who, Ask ask)
{
    if ((t.cut && t.cut->waiting) || t.leavingOnly) {   // [net-611] see resumeTorrent(). [readd-617] r5: quietToLeave
        refuseRun(t, who, ask);
        return;
    }
    if (t.unsureHold) {   // [i77c-618] it runs when the hold ends (holdUnsure)
        t.unsureRan = true;
        return;
    }
    // [ghost-618] r3 the guard holds it paused (no row names it): it runs when the guard lets it go (guardRelease)
    if (m_expectRows && t.guard.held && t.guard.judged && !(t.haveStatus && (t.st.is_finished || t.st.is_seeding))) {
        t.guard.paused = true;
        t.guard.autoManaged = t.guard.autoManaged || !quietSeed(t);
        return;
    }
    if (!quietSeed(t))   // [seed-611]
        giveAuto(t, who, ask);   // [ghost-618] r2 (setAutoManaged); [btaway-618] round 8
    runNow(t, who, ask);
}

// [btfix11-618] every note that says "run it later", dropped by a stop: one place, so that no stop forgets one of them
void Worker::forgetRuns(Torrent &t)
{
    t.unsureRan = t.unsureAuto = t.unsureCheck = false;   // the end of a hold for the shared list (holdUnsure)
    t.holdAuto = false;                                   // the end of an upload-only hold (endUploadHold)
    t.guard.paused = t.guard.autoManaged = false;         // the end of a guard's hold (guardRelease)
    t.pauseAfterCheck = false;                            // (stopped now, not at the end of its check)
    t.askedOver = false;
    t.saidNotRun = nullptr;
    if (t.rec.heldRun == 1 || t.rec.heldRun == 2) {       // the end of a rename (finishRename), also after a restart
        t.rec.heldRun = 3;
        persistRecord(t);
    }
}

// [btfix11-618] does something stand that says it must not run now. Only what a stop left behind is asked (stoppedFor, the
// record's notShared and seedPaused) and the holds that last; whether it is finished, over a limit or seeding is off now is
// not worked out here: one that runs is not judged anew
const char *Worker::whyNotRun(const Torrent &t, Ask ask) const
{
    if (ask != Ask::Add) {
        if (t.leavingOnly || t.leavingSoon || t.removing)
            return "it is being removed";
        if (ask == Ask::Check)
            return nullptr;
        if (t.cut && t.cut->waiting)   // [net-611] see resumeTorrent()
            return "a move a stop cut waits for the drive it left";
        if (t.unsureHold)
            return "held until the shared list is taken";
    }
    if (ask == Ask::Asked)
        return nullptr;   // an act of now: it cleared the marks it may clear (resumeTorrent, setSeedingPaused)
    if (t.rec.seedPaused)
        return "its seeding is paused";
    if (t.rec.notShared && !t.askedOver)
        return "a file of it is not shared";
    switch (t.stoppedFor) {
    case Torrent::Stopped::No: break;
    case Torrent::Stopped::Paused: return "it is paused";
    case Torrent::Stopped::SeedLimit: return "its seed limit was reached";
    case Torrent::Stopped::SeedingOff: return "seeding was off when it finished";
    }
    return nullptr;
}

bool Worker::refuseRun(Torrent &t, const char *who, Ask ask)
{
    const char *why = whyNotRun(t, ask);
    if (!why)
        return false;
    if (qstrcmp(why, t.saidNotRun) != 0)   // once until something changes
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "not run:" << why << ", asked by" << who;
    t.saidNotRun = why;
    return true;
}

bool Worker::runNow(Torrent &t, const char *who, Ask ask)
{
    if (refuseRun(t, who, ask))
        return false;
    t.saidNotRun = nullptr;
    t.h.resume();
    return true;
}

void Worker::runBack(Torrent &t, int run, const char *who)
{
    if (t.unsureHold && (run == 1 || run == 2)) {   // [btfix10-618] held for the shared list: that hold's end runs it
        t.unsureRan = true;
        t.unsureAuto = t.unsureAuto || run == 2;
        return;
    }
    if (run == 2)
        giveAuto(t, who);   // [ghost-618] r2 (setAutoManaged); [btaway-618] round 8: not while held upload-only
    if (run == 1 || run == 2)
        runNow(t, who);
    else if (t.pauseAfterCheck && !t.unsureHold)   // it ran only for its check: the rest of it
        runNow(t, "a check", Ask::Check);
}

// [btaway-618] round 8: libtorrent takes an AUTO-MANAGED torrent out of upload mode by itself (torrent::second_tick: after
// optimistic_disk_retry, 600 s by default, counted from when upload mode was set, so at once for a hold older than that).
// A torrent held upload-only until the user says so (Torrent::uploadHold) is never auto-managed while it lasts: the
// queue's flag is given back when the hold ends (endUploadHold)
void Worker::giveAuto(Torrent &t, const char *who, Ask ask)
{
    if (t.uploadHold) {
        t.holdAuto = true;
        return;
    }
    setAutoManaged(t, who, ask);   // [ghost-618] r2: nor while the guard holds it (its release gives it back)
}

// [iss-5] Pause on a finished torrent: no uploads, no announces as a seeder (libtorrent's pause tells the
// trackers "stopped" and closes every connection), its upload rows end now. Kept in the record, so it
// also holds for a torrent restored without resume data, and nothing but the user resumes it.
void Worker::setSeedingPaused(const QString &id, bool paused)
{
    Torrent *t = find(id);
    if (defer(t, [this, id, paused] { setSeedingPaused(id, paused); }))
        return;
    if (afterRename(t, [this, id, paused] { setSeedingPaused(id, paused); })) {   // [iss-12] the record at once, the rest after it
        t->rec.seedPaused = paused;
        if (paused)
            t->rec.heldRun = t->rec.heldRun ? 3 : 0;   // held for the rename: it stays paused afterwards
        else if (t->rec.heldRun == 3 && m_cfg.seedCompleted)
            t->rec.heldRun = 2;   // [btfix11-618] paused and resumed during it: it runs, also after a stop meanwhile
        persistRecord(*t);
        return;
    }
    if (!t || !t->inSession || t->removing)
        return;
    if (t->rec.seedPaused != paused) {
        t->rec.seedPaused = paused;
        persistRecord(*t);
    }
    // [btaway-618] round 6: Resume of a finished torrent whose files are not all there: it fetches what is missing (it
    // is not finished any more until it has it all)
    if (!paused && t->uploadHold)
        letFetch(*t, "the user resumed it");
    if (paused) {
        qCInfo(lcBt) << "seeding of" << t->id << "paused by the user";
        forgetRuns(*t);   // [btfix11-618] nor does the end of a hold run it (its mark: Record::seedPaused)
        t->h.unset_flags(lt::torrent_flags::auto_managed);
        t->h.pause();
        endUploads(t->id, MX_TT("Stopped: seeding paused"));
    } else {
        t->h.clear_error();
        // [iss-47] a torrent the seeding limit stopped seeds again when the user resumes it: the limit counts from now
        if (t->rec.seedLimitReached) {
            const lt::torrent_status st = t->haveStatus ? t->st : t->h.status(kStatusFlags);
            t->rec.seedLimitReached = false;
            t->rec.seedBaseUpload = st.all_time_upload;
            t->rec.seedBaseSecs = std::chrono::duration_cast<std::chrono::seconds>(st.seeding_duration).count();
            persistRecord(*t);
            qCInfo(lcBt) << "seed limit of" << t->id << "lifted by the user: counted again from" << t->rec.seedBaseUpload << "bytes sent";
        }
        // the shared-files rule decides as before: a torrent it stopped stays stopped
        if (t->rec.seedLimitReached || t->rec.notShared || (!m_cfg.seedCompleted && t->rec.seededPath.isEmpty())) {
            qCInfo(lcBt) << "seeding of" << t->id << "no longer paused by the user, but it does not seed:"
                         << (t->rec.seedLimitReached ? "seed limit reached" : t->rec.notShared ? "not shared" : "seeding is off");
        } else {
            qCInfo(lcBt) << "seeding of" << t->id << "resumed by the user";
            noteRunsOpenly(*t);
            t->stoppedFor = Torrent::Stopped::No;   // [btfix11-618]
            t->unsureCheck = false;
            if (!t->unsureHold)
                t->pauseAfterCheck = false;
            runAgain(*t, "a resume of its seeding", Ask::Asked);
        }
    }
    t->resumeDirty = true;
    refreshSoon(t->id);
}

namespace {
// [bundle-1] a file on the disk that holds no byte: empty (Windows: libtorrent opens a file it is told to want and does
// not size a sparse one), or one hole (Linux, macOS: it is truncated to its size, sparse). Unknown = it holds data.
bool holdsNoData(const QString &path)
{
    const QFileInfo fi(path);
    if (!fi.isFile() || fi.isSymLink())
        return false;
    if (fi.size() == 0)
        return true;
#if !defined(Q_OS_WIN) && defined(SEEK_DATA)
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const off_t at = ::lseek(fd, 0, SEEK_DATA);
    const int err = errno;
    ::close(fd);
    return at < 0 && err == ENXIO;
#else
    return false;
#endif
}
} // namespace

// [frag-611] The origin of a file libtorrent made. Before libtorrent can write a byte of a file it wants (the add of a
// .torrent, the names decided, every later wish), the worker notes which of them are not on the disk: only such a
// file can be libtorrent's own. A file on the disk then (the user's, another program's, one this torrent left before)
// never gets an origin. When libtorrent has begun one of them and it is on the disk, its identity is noted (dev, inode,
// birth time; Windows: volume, file id, creation time): the disposer compares it right before a delete, and only then
// are the blocks libtorrent wrote of pieces it does not have taken as its own. The content rule runs as well
bool Worker::noteAbsent(Torrent &t, const lt::file_storage &fs, const std::vector<lt::download_priority_t> &want, const std::string &save)
{
    bool changed = false;
    for (std::size_t i = 0; i < want.size() && int(i) < fs.num_files(); ++i) {
        const lt::file_index_t fi{static_cast<int>(i)};
        if (want[i] == lt::dont_download || fs.pad_file_at(fi) || fs.file_size(fi) == 0 || t.rec.absent.contains(int(i)))
            continue;
        const QString path = QString::fromStdString(diskPath(fs, t.rec.names, fi, save));
        if (QFileInfo(path).exists() || QFileInfo(path).isSymLink())
            continue;   // on the disk before: never an origin
        t.rec.absent.insert(int(i));
        t.rec.origins.remove(int(i));
        bookOrigins(t);   // [i77-618] gone for the reader at once
        changed = true;
    }
    return changed;
}

// [frag-611] The change time of a file libtorrent made, noted while libtorrent writes it. The modification time proves
// nothing (cp -p, rsync -t, touch -r and copy tools on Windows write over a file in place and set an old one); the change
// time moves with every write and every change of names, times or rights, and they cannot set it. It is looked at
//   * every 2 s while the file's progress grows (libtorrent writes it): noted;
//   * once when the progress has stood still for 5 s, after a flush of the torrent (every block counted until then is
//     written when the flush is done): noted, the file is settled. The 5 s only gather the files of one flush; no time
//     margin is needed, the flush is the bound;
//   * before the release of a drop (after its flush) and before OctoMX renames or moves the file: noted while it is not
//     settled (libtorrent's writes of the last seconds), and while it is settled a change is somebody else's write;
//   * after OctoMX's own rename or move (they move it too): noted;
//   * at the first look after a start: noted when it was not settled at the last write of the record, else the rule;
//   * at every look while it is settled, unwanted and not complete (only such a file can go by its blocks): the rule.
//   A rule look takes a change for libtorrent's when the file was not settled, or when libtorrent writes it now
//   (libtorrentWriting, asked after the look at the file): the growth is noted at the next look anyway.
// A change time that moved while the progress did not grow and the file was settled is somebody else's write: the file
// has no origin from then on (its blocks never count). At the delete the change time on the open file may not be later
// than the noted one (disposer.cpp). A copy over the file while libtorrent still writes it is not told apart: that
// write is taken for libtorrent's (the remaining case, docs/status/frag-611.md)
// [frag-611] read after the look at the file: a block libtorrent wrote before it is counted in the file's progress by
// now (writtenProgress counts blocks being written and written ones of pieces it does not have yet, and had pieces). A
// piece that failed its hash in between takes its blocks out again: the file then stays, on doubt
// [frag-611] the bytes of each file that libtorrent wrote or has queued for writing: had pieces, and the blocks being
// written or written of pieces it does not have. file_progress without flags also counts the bytes received so far of a
// block still in flight (requested): that count grows while nothing is written, and a block that never completes is
// never written. A look that saw such growth took a user's write one second after libtorrent's last block for
// libtorrent's (bt_frag_origin writeBeforeSettle(untick), under load). Every block counted here is on the disk once a
// flush asked after this call is done
void Worker::writtenProgress(const Torrent &t, std::vector<std::int64_t> &fp) const
{
    fp.clear();
    if (!t.ti)
        return;
    const lt::file_storage &fs = t.ti->layout();
    std::vector<lt::partial_piece_info> q;
    lt::typed_bitfield<lt::piece_index_t> have;
    // [load-612] libtorrent may release a removed torrent between is_valid() and a call: the call throws. Seen in
    // swapRemoved (the rule's look at a file that goes, on a busy machine): the exception left the drop there, the torrent
    // out of the session and no answer to the engine. Nothing of it is being written then
    try {
        // test seam: the torrent that left is released right after is_valid() said it was there
        if (Q_UNLIKELY(t.swap.step == Torrent::Swap::Adding) && qEnvironmentVariableIsSet("MX_TEST_DROP_HANDLE_GONE"))
            throw lt::system_error(lt::errors::invalid_torrent_handle);
        if (!t.h.is_valid())
            return;
        // [own2-612] the queue first, then the pieces it has: two looks, and libtorrent goes on between them. A piece
        // leaves the queue only as one it has (its hash passed, every block written) or as nothing (failed); after a
        // pause none comes into it. Looked at the other way round (file_progress, then the queue), a piece whose hash
        // passed between the looks was in neither: a file it had written into counted nothing (seen once under a heavy
        // load: the word as the torrent left missed one of 56 files)
        t.h.get_download_queue(q);
        static const int lookGapMs = qEnvironmentVariableIntValue("MX_TEST_WORD_LOOK_GAP_MS");   // test seam
        if (Q_UNLIKELY(lookGapMs > 0))
            QThread::msleep(lookGapMs);
        have = t.h.status(lt::torrent_handle::query_pieces).pieces;
    } catch (const std::exception &e) {
        qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "its progress is not known any more:" << e.what();
        fp.clear();
        return;
    }
    // each piece once: all of it when libtorrent has it, else its blocks written or being written
    fp.assign(std::size_t(fs.num_files()), 0);
    for (const lt::piece_index_t p : have.range()) {
        if (!have.get_bit(p))
            continue;
        std::int64_t off = static_cast<std::int64_t>(static_cast<int>(p)) * fs.piece_length();
        std::int64_t size = fs.piece_size(p);
        for (lt::file_index_t f = fs.file_index_at_offset(off); size > 0 && f < fs.end_file(); ++f) {
            const std::int64_t add = std::min(size, fs.file_offset(f) + fs.file_size(f) - off);
            if (add <= 0)
                continue;
            fp[std::size_t(static_cast<int>(f))] += add;
            off += add;
            size -= add;
        }
    }
    for (const lt::partial_piece_info &pp : q) {
        if (pp.piece_index < have.end_index() && have.get_bit(pp.piece_index))
            continue;   // counted whole above
        const int psize = fs.piece_size(pp.piece_index);
        for (int b = 0; b < pp.blocks_in_piece; ++b) {
            const auto st = pp.blocks[b].state;
            if (st != lt::block_info::writing && st != lt::block_info::finished)
                continue;
            const int bs = b * lt::default_block_size, len = std::min(lt::default_block_size, psize - bs);
            if (len <= 0)
                continue;
            for (const lt::file_slice &sl : fs.map_block(pp.piece_index, bs, len))
                if (sl.size > 0 && std::size_t(static_cast<int>(sl.file_index)) < fp.size())
                    fp[std::size_t(static_cast<int>(sl.file_index))] += sl.size;
        }
    }
    if (Q_UNLIKELY(!t.dipSeam.empty()) && m_clock.elapsed() < t.dipUntilMs)   // [stay-612] test seam (MX_TEST_ORIGIN_DIP)
        for (const auto &[i, v] : t.dipSeam)
            if (std::size_t(i) < fp.size())
                fp[std::size_t(i)] = qMin<std::int64_t>(fp[std::size_t(i)], v);
}

// [stay-612] a piece written back after the check of a finished torrent whose unwanted files went: the files it reaches
// into (the wanted ones) are written by libtorrent, as at a growth: looked at after the next flush, not by the rule (seen
// in tst_engine_widen's twice row: the end of file 1 written back, its count the same before and after, and the change
// of that write taken for another program's: file 1 lost its origin)
void Worker::putOwnWrites(Torrent &t, int piece)
{
    if (!t.ti)
        return;
    const lt::file_storage &fs = t.ti->layout();
    for (const lt::file_slice &sl : fs.map_block(lt::piece_index_t(piece), 0, fs.piece_size(lt::piece_index_t(piece)))) {
        const int f = static_cast<int>(sl.file_index);
        auto w = t.watch.find(f);
        if (sl.size <= 0 || w == t.watch.end() || !t.rec.origins.contains(f))
            continue;
        w->second.grewMs = m_clock.elapsed();
        if (w->second.settled) {
            w->second.settled = false;
            QVariantMap m = t.rec.origins.value(f);
            m.insert(QStringLiteral("still"), QStringLiteral("0"));
            m.remove(QStringLiteral("prog"));
            t.rec.origins.insert(f, m);
            t.notesDirty = true;
        }
    }
}

bool Worker::libtorrentWriting(Torrent &t, int i) const
{
    std::vector<std::int64_t> progress;   // empty when the torrent is not in the session (writtenProgress)
    writtenProgress(t, progress);
    const auto w = t.watch.find(i);
    return w != t.watch.end() && std::size_t(i) < progress.size() && progress[std::size_t(i)] > w->second.progress;
}

bool Worker::lookOrigin(Torrent &t, int i, Look how, const QString &at)
{
    if (!t.ti || !t.rec.origins.contains(i))
        return false;
    const lt::file_storage &fs = t.ti->layout();
    const std::string save = t.haveStatus && !t.st.save_path.empty() ? t.st.save_path : t.rec.savePath.toStdString();
    const mx::FileIdentity now = mx::fileIdentityOf(!at.isEmpty() ? at : QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(i), save)));
    QVariantMap m = t.rec.origins.value(i);
    const mx::FileIdentity o = mx::FileIdentity::fromVariant(m);
    if (!now.known || !o.sameFile(now) || now.changed == 0 || now.changed == o.changed)
        return false;   // not the file (the delete keeps it), no change time (nothing goes by blocks), or unchanged
    const auto w = t.watch.find(i);
    const bool settled = w != t.watch.end() ? w->second.settled : m.value(QStringLiteral("still")).toString() == QLatin1String("1");
    if (how == Look::Libtorrent || how == Look::Ours || (how == Look::Rule && (!settled || libtorrentWriting(t, i)))) {
        m.insert(QStringLiteral("changed"), QString::number(now.changed));
        t.rec.origins.insert(i, m);
        t.notesDirty = true;
        return true;
    }
    qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << "was changed by another program after libtorrent wrote it: not taken as libtorrent's any more";
    t.rec.origins.remove(i);
    bookOrigins(t);   // [i77-618] gone for the reader at once
    t.rec.absent.remove(i);
    t.watch.erase(i);
    t.notesDirty = true;
    return true;
}

// [frag-611] after the flush: what libtorrent received before it was asked for is on the disk, the change time now is
// libtorrent's last one. The progress the next looks compare with stays the one at the ask (blocks counted after it
// may still be on their way to the file: the next look sees them as growth, flushes again and looks again).
// Written with the record now only at the close (persist); else with the notes, at most every 30 s: a start takes an
// origin only when the file is unchanged since the change time written (checkOriginsAtStart)
bool Worker::settleOrigins(Torrent &t, bool persist)
{
    t.settleFlushAt = 0;
    for (auto &kv : t.watch) {
        if (kv.second.settled || kv.second.grewMs > t.settleAskedMs || !t.rec.origins.contains(kv.first))
            continue;
        lookOrigin(t, kv.first, Look::Libtorrent);
        if (!t.rec.origins.contains(kv.first))
            continue;
        kv.second.settled = true;
        kv.second.notedMs = m_clock.elapsed();
        QVariantMap m = t.rec.origins.value(kv.first);
        m.insert(QStringLiteral("still"), QStringLiteral("1"));
        m.insert(QStringLiteral("prog"), QString::number(kv.second.progress));
        t.rec.origins.insert(kv.first, m);
        t.notesDirty = true;
    }
    if (!persist || !t.notesDirty)
        return false;
    t.notesDirty = false;
    t.notesSavedMs = m_clock.elapsed();
    persistRecord(t);
    return true;
}

// [frag-611] libtorrent stopped writing files of the torrent (a pause, an untick): the flush is asked for now and the
// files are looked at as soon as it is done, not at the next look that finds them still
void Worker::settleSoon(Torrent &t)
{
    if (!t.ti || !t.h.is_valid())
        return;
    t.settleAskedMs = m_clock.elapsed();
    takeGrowth(t);
    bool any = false;
    for (const auto &kv : t.watch)
        any = any || !kv.second.settled;
    if (!any)
        return;
    askFlush(t);
    t.settleFlushAt = t.flushesAsked;
}

// [frag-611] a flush that a drop waits for: the files being written (also those grown since the last look) are looked
// at when it is done, before the drop's own looks by the rule (else libtorrent's last blocks before the flush, not
// noted yet, would be taken for somebody else's write and the file would lose its origin)
void Worker::flushAndSettle(Torrent &t)
{
    t.settleAskedMs = m_clock.elapsed();
    if (t.h.is_valid())
        takeGrowth(t);
    askFlush(t);
    t.settleFlushAt = t.flushesAsked;
}

// [frag-611] right before a flush is asked for (a pause, an untick, going offline, the end): a file whose progress grew
// since the last look got blocks after it, before the pause or the untick took effect (found: 16 KiB counted after the
// last look, the next look took them for growth and the user's write after the pause for libtorrent's). It is being
// written: not settled, its progress now; then the progress of every file being written (takeProgress)
void Worker::takeGrowth(Torrent &t)
{
    std::vector<std::int64_t> fp;
    writtenProgress(t, fp);
    for (auto &kv : t.watch)
        if (std::size_t(kv.first) < fp.size() && fp[std::size_t(kv.first)] > kv.second.progress) {
            kv.second.progress = fp[std::size_t(kv.first)];
            kv.second.grewMs = qMin(m_clock.elapsed(), t.settleAskedMs);
            kv.second.settled = false;
        }
    takeProgress(t);
}

// [frag-611] the progress of each file being written as libtorrent counts it now, right before a flush is asked for:
// every block counted was queued for writing before the flush (both go through libtorrent's network thread in this
// order), so it is on the disk when the flush is done and a look after it does not take it for new growth
void Worker::takeProgress(Torrent &t)
{
    std::vector<std::int64_t> fp;
    writtenProgress(t, fp);
    for (auto &kv : t.watch)
        if (!kv.second.settled && std::size_t(kv.first) < fp.size())
            kv.second.progress = qMax<qint64>(kv.second.progress, fp[std::size_t(kv.first)]);
}

// [frag-611] going offline (the end: markForEnd, settleAfterEnd): the session is paused and every flush asked for is
// done; a block still written after it moves the change time without growth, and a look by the rule takes the origin
// away (the file stays). Each file still being written, or grown since the last look (takeGrowth), is looked at now
// and settled, and its record written: one write for each torrent with something to note. A torrent whose flush did
// not end keeps what it had (a start keeps its origins only when the files are unchanged since)
void Worker::settleForClose()
{
    int n = 0;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.ti || !t.inSession || t.removing || (t.watch.empty() && !t.notesDirty) || t.flushesDone < t.flushesAsked)
            continue;
        t.settleAskedMs = m_clock.elapsed();
        if (t.h.is_valid())
            takeGrowth(t);
        n += settleOrigins(t, true) ? 1 : 0;
    }
    if (n > 0)
        qCInfo(lcBt) << "the files being written were looked at for the close:" << n << "torrents";
}

// [frag-611] the end (teardown), before the session ends: the session is paused and flushed, but a block that came
// before the pause took effect may still be written while it ends. The files being written (also those grown since the
// last look: takeGrowth) are marked with the progress now; they are looked at and settled when the session has ended
// (settleAfterEnd), when nothing of libtorrent writes any more. A write by another program between this moment and the
// session's end is the one window of the end (about a second; the end waits at most endLimitMs for the session)
void Worker::markForEnd()
{
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        t.endLook.clear();
        if (!t.ti || !t.inSession || t.removing || t.watch.empty() || !t.h.is_valid())
            continue;
        t.settleAskedMs = m_clock.elapsed();
        takeGrowth(t);
#ifdef MX_TEST_HOOKS
        if (m_testEndUnsettled)   // [readd-617] r3 tests: as if libtorrent had written every file of it just now
            for (auto &w : t.watch) {
                w.second.settled = false;
                w.second.grewMs = 0;
            }
#endif
        for (const auto &w : t.watch)
            if (!w.second.settled)
                t.endLook.insert(w.first);
    }
}

void Worker::settleAfterEnd()
{
    int n = 0;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (t.endLook.empty())
            continue;
        const qint64 now = m_clock.elapsed();
        for (int i : t.endLook)
            if (auto w = t.watch.find(i); w != t.watch.end()) {
                w->second.settled = false;
                w->second.grewMs = qMin(w->second.grewMs, now);
            }
        t.endLook.clear();
        t.settleAskedMs = now;
        n += settleOrigins(t, true) ? 1 : 0;
    }
    if (n > 0)
        qCInfo(lcBt) << "the files being written were looked at after the session's end:" << n << "torrents";
}

// [frag-611] a start, before libtorrent can write a file of the torrent: a change since the change time noted was not
// libtorrent's (OctoMX was closed, or ended without the close: a kill, a power cut). Such a file has no origin any
// more and stays where the delete is concerned; an unchanged one is settled (its progress then is the one at the first
// look, unless it was settled when written: then the one written)
void Worker::checkOriginsAtStart(Torrent &t, const std::string &save)
{
    if (!t.ti || t.rec.origins.isEmpty())
        return;
    const lt::file_storage &fs = t.ti->layout();
    bool changed = false;
    const QList<int> keys = t.rec.origins.keys();
    for (int i : keys) {
        if (i < 0 || i >= fs.num_files())
            continue;
        QVariantMap m = t.rec.origins.value(i);
        if (!m.contains(QStringLiteral("changed")))
            continue;   // noted before change times were: noteOrigins() takes it away
        const mx::FileIdentity o = mx::FileIdentity::fromVariant(m);
        const mx::FileIdentity now = mx::fileIdentityOf(QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(i), save)));
        if (!now.known || !o.sameFile(now) || now.changed == 0)
            continue;   // gone (the look for gone files), another file or no change time (the delete keeps it)
        if (now.changed == o.changed) {
            if (m.value(QStringLiteral("still")).toString() != QLatin1String("1")) {
                m.insert(QStringLiteral("still"), QStringLiteral("1"));
                m.remove(QStringLiteral("prog"));
                t.rec.origins.insert(i, m);
                changed = true;
            }
            continue;
        }
        qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << "was changed while OctoMX did not run: not taken as libtorrent's any more";
        t.rec.origins.remove(i);
        bookOrigins(t);   // [i77-618] gone for the reader at once
        t.rec.absent.remove(i);
        changed = true;
    }
    if (changed)
        persistRecord(t);
}

// [frag-611] OctoMX renamed a file of a drop (set aside, or put back): the change time the rename gave it is noted when
// the file is the one noted and was unchanged right before the rename
void Worker::noteRenamedOrigin(Torrent &t, const std::shared_ptr<const lt::torrent_info> &ti, const std::string &save, const QString &from,
                               const QString &to, const mx::FileIdentity &before)
{
    if (!ti) return;
    const lt::file_storage &fs = ti->layout();
    for (int i = 0; i < fs.num_files(); ++i) {
        if (!t.rec.origins.contains(i) || QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(i), save)) != from) continue;
        QVariantMap m = t.rec.origins.value(i);
        const mx::FileIdentity o = mx::FileIdentity::fromVariant(m);
        const mx::FileIdentity now = mx::fileIdentityOf(to);
        if (!before.known || !o.sameFile(before) || before.changed != o.changed || !now.known || !o.sameFile(now)) continue;
        m.insert(QStringLiteral("changed"), QString::number(now.changed));
        t.rec.origins.insert(i, m);
    }
}

void Worker::noteOursAll(Torrent &t)
{
    const QList<int> keys = t.rec.origins.keys();
    for (int i : keys)
        lookOrigin(t, i, Look::Ours);
    if (t.notesDirty) {
        t.notesDirty = false;
        persistRecord(t);
    }
}

void Worker::noteOrigins(Torrent &t, qint64 nowMs)
{
    if (t.rec.absent.isEmpty() || !t.ti || !t.inSession || t.naming > 0 || t.renaming)
        return;
    // [frag-611] every second (each tick) while a file is written or was noted in the last 5 s, else every 2 s
    bool busy = t.settleFlushAt > 0;
    for (const auto &kv : t.watch)
        busy = busy || !kv.second.settled || nowMs - kv.second.notedMs < 5000;
    if (nowMs - t.originLookMs < (busy ? 900 : 2000))
        return;
    t.originLookMs = nowMs;
    const lt::file_storage &fs = t.ti->layout();
    const std::string save = t.haveStatus && !t.st.save_path.empty() ? t.st.save_path : t.rec.savePath.toStdString();
    bool changed = false;
    std::vector<std::int64_t> fp;
    writtenProgress(t, fp);
    // only the files libtorrent has begun (a block of them came, now or before: a piece that failed its check takes its
    // blocks out of the progress): the others are not looked at
    for (int i : std::as_const(t.rec.absent))
        if (i < int(fp.size()) && fp[std::size_t(i)] > 0)
            t.begun.insert(i);
    const QSet<int> absent = t.rec.absent;   // a copy: the loop removes from t.rec.absent
    for (int i : absent) {
        if (t.rec.origins.contains(i) || !t.begun.count(i))
            continue;
        const mx::FileIdentity id = mx::fileIdentityOf(QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(i), save)));
        if (!id.known)
            continue;   // not written yet: looked at again
        if (!id.proves()) {   // [frag-611] a file system without birth times: no origin, not looked at again
            t.rec.absent.remove(i);
            changed = true;
            continue;
        }
        t.rec.origins.insert(i, id.toVariant());   // with its change time now
        Torrent::OriginWatch &w = t.watch[i];
        w.progress = i < int(fp.size()) ? fp[std::size_t(i)] : 0;
        w.grewMs = nowMs;
        w.settled = false;
        changed = true;
    }
    // the change times of the files with an origin (lookOrigin)
    bool settle = false;
    const QList<int> keys = t.rec.origins.keys();
    for (int i : keys) {
        qint64 p = i < int(fp.size()) ? fp[std::size_t(i)] : 0;
        auto w = t.watch.find(i);
        if (w == t.watch.end()) {   // the first look in this session
            if (!t.rec.origins.value(i).contains(QStringLiteral("changed"))) {
                // noted before change times were (6.11 step 1): what happened to it since is not known, no origin
                t.rec.origins.remove(i);
                bookOrigins(t);   // [i77-618] gone for the reader at once
                t.rec.absent.remove(i);
                changed = true;
                continue;
            }
            Torrent::OriginWatch nw;
            nw.progress = p;
            nw.settled = t.rec.origins.value(i).value(QStringLiteral("still")).toString() == QLatin1String("1");
            bool progOk = false;   // [frag-611] settled at the close: what libtorrent wrote since the start is its own
            const qint64 prog = t.rec.origins.value(i).value(QStringLiteral("prog")).toString().toLongLong(&progOk);
            if (nw.settled && progOk && prog >= 0 && prog <= p)
                nw.progress = prog;
            nw.grewMs = nowMs;
            t.watch[i] = nw;
            if (lookOrigin(t, i, nw.settled ? Look::Rule : Look::Libtorrent))
                changed = true;
            continue;
        }
        // [frag-611] a change time is noted only after a flush: libtorrent received blocks of the file since the last
        // look (its progress grew), the flush is asked for now and the file is looked at when it is done (settleOrigins:
        // every block counted until now is on the disk then). Between those notes the rule looks at it: right after a
        // note (5 s: the time a user's write would otherwise fall into) and while it is unwanted and incomplete (only
        // such a file can go by its blocks), a changed time without growth is somebody else's write.
        // [stay-612] A count that went down is libtorrent's too: blocks it had counted as written or being written that
        // it asks for again (seen at an untick: 4 blocks of a piece back to "requested", their write landed after the
        // note), or a piece that failed its check. It writes those blocks again: the file is being written, as at a growth
        // (before, the change of its write was taken for another program's and the file lost its origin)
        if (Q_UNLIKELY(qEnvironmentVariableIsSet("MX_TEST_ORIGIN_DIP")) && w->second.settled && nowMs - w->second.notedMs < 5000
            && i == qEnvironmentVariableIntValue("MX_TEST_ORIGIN_DIP") && !t.dipSeam.count(i)) {   // [stay-612] test seam
            // a block below the count at the note, for this look (also for libtorrentWriting), as libtorrent's own count
            // was while the blocks it asked for again had not come yet
            t.dipSeam[i] = w->second.progress - lt::default_block_size;
            t.dipUntilMs = nowMs + 500;
            p = qMin(p, t.dipSeam[i]);
            qCWarning(lcBt) << "MX_TEST_ORIGIN_DIP: the count of file" << i << "goes down by a block after its note";
        }
        if (p != w->second.progress) {
            w->second.progress = p;
            w->second.grewMs = nowMs;
            if (w->second.settled) {   // written again (a start keeps the origin only if the file is unchanged since the note)
                w->second.settled = false;
                QVariantMap m = t.rec.origins.value(i);
                m.insert(QStringLiteral("still"), QStringLiteral("0"));
                m.remove(QStringLiteral("prog"));
                t.rec.origins.insert(i, m);
                t.notesDirty = true;
            }
            settle = true;
        } else {
            w->second.progress = qMin(w->second.progress, p);   // a piece that failed its check
            if (!w->second.settled) {
                settle = true;   // grew after the flush that was asked, or none could be asked yet
            } else if (nowMs - w->second.notedMs < 5000
                       || (std::size_t(i) < t.filePrio.size() && t.filePrio[std::size_t(i)] == lt::dont_download
                           && p < fs.file_size(lt::file_index_t(i)))) {
                if (lookOrigin(t, i, Look::Rule) && !t.rec.origins.contains(i))
                    changed = true;   // taken away: written at once
            }
        }
    }
    if (settle && t.settleFlushAt == 0) {
        t.settleAskedMs = nowMs;
        takeProgress(t);
        askFlush(t);
        t.settleFlushAt = t.flushesAsked;
    }
    if (t.notesDirty && nowMs - t.notesSavedMs >= 30000)   // the notes while it grows: at most every 30 s
        changed = true;
    // a file with an origin that is gone (deleted, by the engine or anyone): no origin, and none again until a new wish
    // finds it not on the disk (looked at every 30 s)
    const bool lookGone = nowMs - t.originGoneMs >= 30000;
    if (lookGone)
        t.originGoneMs = nowMs;
    bool gone = false;
    for (auto it = t.rec.origins.begin(); lookGone && it != t.rec.origins.end();) {
        if (!QFileInfo::exists(QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(it.key()), save)))) {
            t.rec.absent.remove(it.key());
            it = t.rec.origins.erase(it);
            gone = changed = true;
        } else {
            ++it;
        }
    }
    // [i77-618] gone for the reader before this turn of the worker ends (as an answer of the worker was); not in the
    // loop: the book's copy shares the map and the loop's end() would make a copy the iterator is not of
    if (gone)
        bookOrigins(t);
    if (changed) {
        t.notesDirty = false;
        t.notesSavedMs = nowMs;
        persistRecord(t);
    }
}

// [btaway-618] round 6 (the general rule): every piece of the files wanted is in the resume data
bool Worker::wholeInParams(const lt::add_torrent_params &atp)
{
    if (atp.flags & lt::torrent_flags::seed_mode)
        return true;
    if (!atp.ti || !atp.ti->is_valid())
        return false;
    const lt::file_storage &fs = atp.ti->layout();
    bool any = false;
    for (int i = 0; i < fs.num_files(); ++i) {
        const lt::file_index_t fi(i);
        if (fs.pad_file_at(fi) || fs.file_size(fi) <= 0
            || (std::size_t(i) < atp.file_priorities.size() && atp.file_priorities[std::size_t(i)] == lt::dont_download))
            continue;
        any = true;
        const lt::piece_index_t first = fs.map_file(fi, 0, 1).piece, last = fs.map_file(fi, fs.file_size(fi) - 1, 1).piece;
        for (lt::piece_index_t p = first; p <= last; ++p)
            if (static_cast<int>(p) >= atp.have_pieces.size() || !atp.have_pieces.get_bit(p))
                return false;
    }
    return any;
}

// [btaway-618] round 6: upload-only from its add on (Torrent::uploadHold)
void Worker::holdInParams(Torrent &t, lt::add_torrent_params &atp)
{
    t.holdAuto = bool(atp.flags & lt::torrent_flags::auto_managed);
    atp.flags |= lt::torrent_flags::upload_mode;
    atp.flags &= ~lt::torrent_flags::auto_managed;   // libtorrent ends the upload mode of an auto-managed one by itself
    t.uploadHold = true;
    t.notWhole = false;
}

// [btaway-618] round 6: it may fetch now (the user's Resume, its row run by the engine, a check asked for): the hold
// ends, and a finished one is not finished any more until it has every piece again (checkFinished sets it)
bool Worker::letFetch(Torrent &t, const char *why)
{
    if (t.leavingSoon || t.leavingOnly || t.removing)
        return false;   // [ghost-618] r6 its removal is asked: nothing more is fetched (leavingSoon)
    const bool held = t.uploadHold;
    if (!endUploadHold(t, why))
        return false;   // [btaway-618] round 8c/8d: a file judged changed at the start (endUploadHold's gate)
    if (t.rec.completeKnown && t.rec.complete) {
        t.rec.complete = false;
        persistRecord(t);
    }
    if (held && t.inSession)
        wakeTorrent(t);
    return true;
}

// [btaway-618] round 8d: Record::changedKept loses a file only when that file is found right (its own pieces all there:
// a check found them so, or they were fetched after a check that may repair); never because the torrent is whole while
// that file is not wanted
void Worker::changedKeptFound(Torrent &t)
{
    if (t.rec.changedKept.isEmpty() || !t.inSession || !t.ti)
        return;
    std::vector<std::int64_t> fp;
    t.h.file_progress(fp, lt::torrent_handle::piece_granularity);
    const lt::file_storage &fs = t.ti->layout();
    bool changed = false;
    for (auto it = t.rec.changedKept.begin(); it != t.rec.changedKept.end();) {
        const int i = it.key();
        if (i >= 0 && i < fs.num_files() && std::size_t(i) < fp.size() && fp[std::size_t(i)] >= fs.file_size(lt::file_index_t(i))) {
            qCInfo(lcBt) << "torrent" << t.id.left(8) << "file" << i << "that changed while OctoMX did not run is found right now";
            it = t.rec.changedKept.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed)
        persistRecord(t);
}

// [btaway-618] round 8d: a torrent whose hold had ended (a check found the files it wanted whole) is held again before a
// file kept after a change is wanted again: endUploadHold's gate then decides
void Worker::holdForChangedKept(Torrent &t)
{
    if (t.uploadHold || !t.inSession || !t.rec.seededPath.isEmpty())
        return;
    t.uploadHold = true;
    t.notWhole = false;
    t.holdAuto = bool(t.h.flags() & lt::torrent_flags::auto_managed);
    t.h.unset_flags(lt::torrent_flags::auto_managed);
    t.h.set_flags(lt::torrent_flags::upload_mode);
    qCInfo(lcBt) << "torrent" << t.id.left(8) << "a file of it that changed while OctoMX did not run is wanted again: held";
}

// [btaway-618] round 6: the hold ends (found whole, or the user resumed it)
bool Worker::endUploadHold(Torrent &t, const char *why)
{
    if (!t.uploadHold)
        return true;
    // [btaway-618] round 8c/8d: a file judged changed at the start and kept at its name is written into only on a road on
    // which a check was asked for in this session (Verify File's repair, the engine's check after an unclean stop and its
    // repair): every end of the hold comes here (letFetch, a file ticked, found whole)
    if (!t.rec.changedKept.isEmpty() && !t.checkAsked) {
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "is not let fetch (" << why << "): a file of it changed while OctoMX did not run and"
                     << "no check was asked for since: nothing is written into it";
        return false;
    }
    t.uploadHold = false;
    t.holdUntilRow = false;
    t.holdForCheck = false;
    t.checkAsked = false;   // [btaway-618] round 8d: spent when the hold ends (its repair's run, or found whole)
    const bool was = std::exchange(t.notWhole, false);
    if (t.leavingSoon || t.leavingOnly) {   // [ghost-618] r6 it leaves: upload only and never auto-managed until then
        t.holdAuto = false;
        return true;
    }
    if (t.inSession) {
        // [ghost-618] r5 upload_mode has two owners: while the guard holds it (no row names it yet) its release lifts it
        // (uploadOnlyFree: this hold no longer counts), and auto_managed waits for the release as well (setAutoManaged)
        if (!guardHoldsUploadOnly(t))
            t.h.unset_flags(lt::torrent_flags::upload_mode);
        if (std::exchange(t.holdAuto, false) && !t.rec.seedPaused) {
            setAutoManaged(t, "the end of its upload-only hold");
            t.heldSaves = t.resumeAsked;   // [btfix11-618] those asked so far say what it was under the hold (writeResume)
        }
    }
    if (was)
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "may fetch again:" << why;
    return true;
}

// [btaway-618] round 6: a check of a held one ended (torrent_checked_alert): whole, the hold ends; not whole, it stays
// upload-only (it seeds what it has) and fetches nothing until the user resumes it
void Worker::uploadHoldChecked(Torrent &t)
{
    if (!t.uploadHold || !t.inSession)
        return;
    if (t.recheckAfterCheck)
        return;   // [crashlie-618] r2: the check asked for runs after this one: its end decides (nothing fetched meanwhile)
    const lt::torrent_status st = t.h.status({});
    if (st.is_finished || st.is_seeding) {
        if (!endUploadHold(t, "it is whole"))   // round 8d: a file kept after a change, not wanted now: it stays upload-only
            t.notWhole = false;
        return;
    }
    if (std::exchange(t.holdForCheck, false)) {   // [crashlie-618] r2m: said by the engine (its row's state)
        t.notWhole = true;
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "was checked and not every piece it wants was found: it fetches nothing until its row runs it";
        return;
    }
    if (std::exchange(t.notWhole, true))
        return;
    if (t.holdUntilRow) {   // review item 5: not known to be finished: it waits for its row's resume (or the user's)
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "restored with a new record: it fetches nothing until its row runs it";
        return;
    }
    qCWarning(lcBt) << "torrent" << t.id.left(8) << "is finished and its files are not all in its folder: it seeds what it has"
                    << "and fetches nothing until the user resumes it";
    // never paused for this (upload mode keeps it from fetching; the data guard pauses no row's torrent either): whether a
    // finished torrent uploads stays the seeding rules' (seedCompleted, Pause Seeding, the limits)
}

// [btaway-618] round 6: the record's wantFiles leave once a resume data holds the priorities; the wish stays in the
// record (Record::wish) for a start without that resume data. {-1}: no file
void Worker::keepWish(Record &rec)
{
    if (rec.wishKnown || rec.wantFiles.isEmpty())
        return;
    rec.wish.clear();
    for (int i : std::as_const(rec.wantFiles))
        if (i >= 0)
            rec.wish << i;
    rec.wishKnown = true;
}

// [btfix11-618] -1, or the file k that stands in the way: file i lacks a piece it shares with an unwanted file k that is on
// the disk and not the torrent's own (written over since, or somebody else's). libtorrent writes that file's share of the
// piece into it: it keeps a share in its part file only for a file that was not there when it was unticked or at the last
// check, and never looks again (so when the file there came does not matter). The torrent's own: being written, as noted
// (origins, leftOwn: its change time), or by its content. A drive without change times cannot tell: as before
int Worker::writesNeighbour(Torrent &t, int i, const std::function<bool(int)> &staysUnwanted)
{
    const lt::file_storage &fs = t.ti->layout();
    const lt::file_index_t fi(i);
    if (fs.pad_file_at(fi) || fs.file_size(fi) <= 0)
        return -1;
    const QDir save(t.haveStatus && !t.st.save_path.empty() ? QString::fromStdString(t.st.save_path) : t.rec.savePath);
    const auto pathOf = [&](int k) { return QDir::cleanPath(save.filePath(filePathOf(fs, t.rec.names, k))); };
    const auto own = [&](int k, const QString &path) {
        const mx::FileIdentity now = mx::fileIdentityOf(path);
        const auto w = t.watch.find(k);
        if (!now.known || !now.proves() || now.changed == 0 || (w != t.watch.end() && !w->second.settled) || libtorrentWriting(t, k))
            return true;
        for (const QVariantMap &m : {t.rec.origins.value(k), t.rec.leftOwn.value(k)})
            if (const mx::FileIdentity o = mx::FileIdentity::fromVariant(m); o.sameFile(now) && o.changed == now.changed)
                return true;
        QString why;
        return leftoverIsOwn(*t.ti, t.h.status(lt::torrent_handle::query_pieces).pieces, {}, k, path, pathOf, &why);
    };
    for (const lt::piece_index_t p : {fs.map_file(fi, 0, 1).piece, fs.map_file(fi, fs.file_size(fi) - 1, 1).piece})
        for (const lt::file_slice &sl : fs.map_block(p, 0, fs.piece_size(p))) {
            const int k = static_cast<int>(sl.file_index);
            if (k == i || sl.size <= 0 || fs.pad_file_at(sl.file_index) || !staysUnwanted(k))
                continue;
            if (const QString path = pathOf(k); QFileInfo::exists(path) && t.h.is_valid() && !t.h.have_piece(p) && !own(k, path))
                return k;
        }
    return -1;
}

void Worker::applyWanted(Torrent &t, const QList<int> &indexes)
{
    if (!t.ti)
        return;
    t.waitingWish = false;   // [iss-47] round 3: a wish that waited is older than this one
    const lt::file_storage &fs = t.ti->layout();
    std::vector<lt::download_priority_t> v(std::size_t(fs.num_files()), lt::dont_download);
    for (int i : indexes)
        if (i >= 0 && i < fs.num_files() && !fs.pad_file_at(lt::file_index_t(i)))
            v[std::size_t(i)] = lt::default_priority;
    t.refused.clear();   // [btfix11-618] files ticked now that would write into somebody else's file beside them
    QList<int> inTheWay;
    if (t.rec.seededPath.isEmpty() && !t.streamByCache)
        for (std::size_t i = 0; i < v.size() && i < t.filePrio.size(); ++i)
            if (v[i] != lt::dont_download && t.filePrio[i] == lt::dont_download)
                if (const int k = writesNeighbour(t, int(i), [&v](int f) { return v[std::size_t(f)] == lt::dont_download; }); k >= 0) {
                    t.refused << int(i);
                    if (!inTheWay.contains(k)) inTheWay << k;
                }
    if (!t.refused.isEmpty()) {
        qCWarning(lcBt) << "torrent" << t.id.left(8) << "files" << t.refused << "are not made wanted: a piece of each would be written into a file beside it that is not the torrent's";
        for (int i : std::as_const(t.refused))
            v[std::size_t(i)] = lt::dont_download;
        t.refused << inTheWay;   // named with them: the files to move away
        std::sort(t.refused.begin(), t.refused.end());
        if (std::all_of(v.begin(), v.end(), [](lt::download_priority_t p) { return p == lt::dont_download; }))
            v = t.filePrio;   // nothing else was asked: it wants what it wanted
    }
    const bool wasLtFinished = t.haveStatus && t.st.is_finished;
    // newly wanted files that are not complete → the torrent is unfinished again, even if libtorrent
    // completes them before we ever sample an unfinished status (then torrentFinished fires again)
    {
        std::vector<std::int64_t> fp;
        t.h.file_progress(fp, lt::torrent_handle::piece_granularity);
        for (std::size_t i = 0; i < v.size(); ++i) {
            const bool was = i < t.filePrio.size() ? t.filePrio[i] != lt::dont_download : true;
            if (v[i] != lt::dont_download && !was && i < fp.size() && fp[i] < fs.file_size(lt::file_index_t(int(i)))) {
                t.finishedReported = false;
                t.wantsMore = true;   // [mine-614]
                if (t.rec.changedKept.contains(int(i)) && !t.checkAsked)
                    holdForChangedKept(t);   // [btaway-618] round 8d: a file kept after a change ticked again: held first
                // [btaway-618] round 6: the user asked for more: it is not finished, it fetches. Round 8d: through letFetch
                // (its gate: a file kept at its name after a change is not written into; it stays complete and held)
                if (t.rec.complete && letFetch(t, "a file it lacks was ticked")) {
                    t.rec.complete = false;
                    persistRecord(t);
                }
            }
        }
    }
    // [bundle-1] a file that is no longer wanted and holds nothing, made by this session when it was wanted (a widening
    // or Select Files, before any of its data came), goes from the disk before libtorrent hears of it, and so do the
    // folders made for it that are empty now: libtorrent then keeps the edges of the pieces it shares with wanted files
    // in its part file, as for a file that was never wanted, and no empty or hollow file is left beside the wanted ones.
    // A file with any byte stays (libtorrent keeps it as it is), and so does a file that was on the disk before it was
    // wanted (the user's: a torrent seeded in place)
    {
        const std::vector<lt::download_priority_t> now = t.h.get_file_priorities();
        std::vector<std::int64_t> fp;
        t.h.file_progress(fp, lt::torrent_handle::piece_granularity);
        const std::string save = t.haveStatus && !t.st.save_path.empty() ? t.st.save_path : t.rec.savePath.toStdString();
        const QString saveDir = QDir::cleanPath(QString::fromStdString(save));
        bool removed = false;
        for (std::size_t i = 0; i < v.size(); ++i) {
            const bool was = i < now.size() ? now[i] != lt::dont_download : true;
            if (fs.pad_file_at(lt::file_index_t(int(i))) || fs.file_size(lt::file_index_t(int(i))) == 0)
                continue;
            const QString path = QDir::cleanPath(QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(int(i)), save)));
            if (v[i] != lt::dont_download && !was) {
                if (t.rec.freeNamed.remove(int(i)))   // [btaway-618] said once
                    qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << "is wanted now: it is downloaded as"
                                           << userText(QFileInfo(path).fileName()) << "(another file is under its own name)";
                // made wanted now: remember it if it is not on the disk yet, with the folders libtorrent will make for it
                if (QFileInfo::exists(path))
                    continue;
                QStringList dirs;
                for (QString d = QFileInfo(path).absolutePath(); d.startsWith(saveDir + QLatin1Char('/')) && !QFileInfo::exists(d);
                     d = QFileInfo(d).absolutePath())
                    dirs << d;
                t.madeWanted[int(i)] = dirs;
                continue;
            }
            if (v[i] != lt::dont_download || !was)
                continue;
            const auto made = t.madeWanted.find(int(i));
            if (made == t.madeWanted.end())
                continue;
            const QStringList dirs = made->second;
            t.madeWanted.erase(made);
            if ((i < fp.size() && fp[i] > 0) || !holdsNoData(path) || !QFile::remove(path))
                continue;
            removed = true;
            qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "file" << i << "no longer wanted and empty: removed from the disk";
            for (const QString &d : dirs)   // deepest first; rmdir leaves a folder that holds anything
                if (!QDir().rmdir(d))
                    break;
        }
        // libtorrent's open handles of those files are closed before the priorities change (its disk jobs run in order):
        // a file wanted again later is made anew, not written into the removed one
        if (removed)
            askFlush(t);   // [flush-1] counted: an uncounted flush made an earlier answer count for a later ask
    }
    if (t.rec.seededPath.isEmpty() && !t.streamOn) {   // [frag-611] on the disk before libtorrent can write
        const std::string save = t.haveStatus && !t.st.save_path.empty() ? t.st.save_path : t.rec.savePath.toStdString();
        if (noteAbsent(t, fs, v, save))
            persistRecord(t);
    }
    bool unticked = false;   // [frag-611] a file being written that is not wanted any more: flushed and looked at at once
    for (std::size_t i = 0; i < v.size(); ++i)
        unticked = unticked || (v[i] == lt::dont_download && (i >= t.filePrio.size() || t.filePrio[i] != lt::dont_download));
    t.h.prioritize_files(v);
    if (unticked)
        settleSoon(t);
    t.syncAll = true;   // [lt-1] data may leave the part file for the files
    t.syncedInCheck.clear();
    t.filePrio = v;   // ([btaway-618] round 6: the wish goes to the record with the resume data written after it, writeResume())
    applyFirstLast(t);      // [dl-1] file priorities overwrite piece priorities: band pieces again
    applyReservations(t);   // file priorities overwrite piece priorities: re-assert reservations
    applyStreamPriorities(t);   // [str-1] ... and a stream's (else the whole file would be fetched)
    // status() is executed after the posted priority jobs → is_finished reflects the new wishes
    t.st = t.h.status(kStatusFlags);
    t.haveStatus = true;
    if (wasLtFinished && !t.st.is_finished)
        wakeTorrent(t);
    checkFinished(t);
    refreshSoon(t.id);   // file priorities reach the picker only after a disk job
    t.resumeDirty = true;
}

// [iss-47] round 3: libtorrent takes a wish of files when its disk job for it has run (until then get_file_priorities
// gives the one before). A file ticked and unticked before that job ran was made by the job afterwards and stayed, empty
// (libtorrent keeps a file that is there when it is unwanted out of its part file): a wish waits until the one before
// is taken, at most 10 s
bool Worker::wishInFlight(Torrent &t) const
{
    if (!t.inSession || !t.ti || t.filePrio.empty())
        return false;
    const std::vector<lt::download_priority_t> applied = t.h.get_file_priorities();
    for (std::size_t i = 0; i < t.filePrio.size() && i < applied.size(); ++i)
        if ((t.filePrio[i] != lt::dont_download) != (applied[i] != lt::dont_download))
            return true;
    return false;
}

void Worker::setWantedFiles(const QString &id, const QList<int> &indexes)
{
    Torrent *t = find(id);
    if (!t)
        return;
    if (swapAsideNow(*t)) {   // [frag-611] files are aside (out of the session, back, not yet put back): after the put back (D4)
        t->putBackOps.push_back([this, id, indexes] { setWantedFiles(id, indexes); });
        return;
    }
    if (!t->inSession || !t->ti || t->namesHeld) {   // [iss-12] held: applied once its names are decided
        t->pendingWanted = indexes;
        // [btaway-618] round 8: a finished one held out of the session (its folder) and a file it does not want now is
        // ticked: the user asked for more, it fetches when it is added (as applyWanted does in the session)
        if (!t->inSession && t->later && t->uploadHold && t->rec.complete) {
            const std::vector<lt::download_priority_t> &fp = t->later->file_priorities;
            bool more = false;
            for (int i : indexes)
                more |= i >= 0 && std::size_t(i) < fp.size() && fp[std::size_t(i)] == lt::dont_download;
            const bool hadAuto = t->holdAuto;
            if (more && letFetch(*t, "a file it lacks was ticked") && !guardHoldsUploadOnly(*t)) {   // [ghost-618] else the guard's release gives these back
                t->later->flags &= ~lt::torrent_flags::upload_mode;   // round 8d: only when the hold ended (letFetch's gate)
                if (hadAuto && !t->rec.seedPaused)
                    t->later->flags |= lt::torrent_flags::auto_managed;
            }
        }
        return;
    }
    if (t->waitingWish || wishInFlight(*t)) {   // [iss-47] round 3: after the wish before (the latest one wins)
        if (!t->waitingWish)
            t->waitingSinceMs = QDateTime::currentMSecsSinceEpoch();
        t->waitingWish = true;
        t->waitingWanted = indexes;
        return;
    }
    applyWanted(*t, indexes);
    requestResume(*t);
}

void Worker::setPriority(const QString &id, int priority)
{
    Torrent *t = find(id);
    if (!t)
        return;
    t->rec.priority = qBound(-1, priority, 1);
    persistRecord(*t);
    if (!t->inSession)
        return;
    if (priority > 0)
        t->h.queue_position_top();
    else if (priority < 0)
        t->h.queue_position_bottom();
}

void Worker::recheck(const QString &id, unsigned how)
{
    Torrent *t = find(id);
    if (t && t->swap.step != Torrent::Swap::Checking && swapDefer(t, [this, id, how] { recheck(id, how); }))   // [frag-611] D4: after the drop
        return;
    if (heldAsked(t, true))   // [btaway-618] round 8: a torrent held for its folder: the proof again, or refused
        return;
    if (defer(t, [this, id, how] { recheck(id, how); }))
        return;
    if (afterRename(t, [this, id, how] { recheck(id, how); })) {   // [iss-12] once its files are under their new names
        t->rec.afterRename |= Record::kAfterRecheck;   // written down: a stop meanwhile does not lose it
        persistRecord(*t);
        return;
    }
    if (t && t->inSession) {
        const lt::torrent_status st = t->h.status({});
        t->checkAsked = (how & TorrentBackend::RecheckMayRepair) != 0;   // [btaway-618] round 8d: only the two that may repair
        // ==== [crashlie-618] r2: a check of its files planned or running already (BEGIN) ====
        // libtorrent ignores force_recheck() while it checks the resume data, or while a check of the files waits to run:
        // the asker's check ended with the other one (counted from its start, or never: a second check forced on a paused
        // one that the end of the first paused again hung at its percentage). The check of the resume data (which takes
        // what the resume data claims) is waited for and this one asked after it; a full check of the files planned or
        // running (checkInFullNow at the add: every piece read) is this one: it runs now (a paused torrent for the check
        // only) and its end counts
        // r2m: a finished one asked with RecheckNothingFetched fetches nothing while it is checked, whatever the check finds
        // (upload only and not auto-managed); a check that finds every wanted piece gives back what it was
        // (torrent_checked_alert), else its row's resume does (resumeTorrent)
        // [btaway-618] round 8c (the merge): that hold is Torrent::uploadHold (the one answer to "may it fetch now"): only
        // letFetch ends it (the row's resume) or the check's end that finds it whole (uploadHoldChecked: holdAuto gives back
        // auto_managed as it was); giveAuto never makes it auto-managed meanwhile
        if ((how & TorrentBackend::RecheckNothingFetched) && t->rec.seededPath.isEmpty() && !t->leavingOnly && !t->leavingSoon) {
            if (!t->uploadHold) {
                t->uploadHold = true;
                t->notWhole = false;
                t->holdAuto = bool(st.flags & lt::torrent_flags::auto_managed);
            }
            t->holdForCheck = true;
            t->h.unset_flags(lt::torrent_flags::auto_managed);
            t->h.set_flags(lt::torrent_flags::upload_mode);
        }
        const lt::torrent_flags_t flags = t->h.flags();   // (after the hold)
        const bool planned = t->fullCheckRunning || st.state == lt::torrent_status::checking_files;
        // r2m (LOW-3): only the engine's check after an unclean stop joins one planned or running (RecheckJoin); Verify File
        // asks one of its own after it (the pieces that one passed may be older than a change of the files)
        if ((st.state == lt::torrent_status::checking_resume_data && !t->fullCheckRunning) || (planned && !(how & TorrentBackend::RecheckJoin))) {
            t->recheckAfterCheck = true;
            t->recheckAfterHow = how;
            if (planned && (flags & lt::torrent_flags::paused) && !(flags & lt::torrent_flags::auto_managed) && !t->leavingOnly) {
                // the one planned runs (a paused torrent is checked only when it runs), then this one; one that the hold took from
                // the queue goes back there (uploadHoldChecked)
                t->pauseAfterCheck = !(t->holdAuto && !whyNotRun(*t, Ask::Note));
                runNow(*t, "a check", Ask::Check);
            }
            return;
        }
        const bool joined = planned;
        // ==== [crashlie-618] r2 (END) ====
        t->replayed.clear();
        t->restoredHave.clear();
        t->unwritten.clear();
        ++t->checksAsked;
        t->checkRunning = true;   // [iss-5] the pieces it finds are on disk (see piece_finished_alert)
        t->syncedInCheck.clear();   // [eng-1] the user checks: the files may have changed since they were synced
        t->inCheck = true;
        // [ver-1] libtorrent checks a paused torrent only once it runs: let it run for the check, it is
        // paused again as soon as the check has ended (torrent_checked_alert), before it fetches anything
        t->recheckOfFinished = st.is_finished;
        // [btaway-618] round 6: a check asked for without RecheckNothingFetched (an unfinished row's Verify File, a promotion):
        // what it finds missing is fetched, as before (Record::complete is set again by checkFinished). [crashlie-618] r2m:
        // with it (every check of a finished row) nothing is fetched whatever the check finds (the hold above)
        if (!(how & TorrentBackend::RecheckNothingFetched) && (t->uploadHold || (t->rec.completeKnown && t->rec.complete)))
            letFetch(*t, "a check was asked for");
        if ((flags & lt::torrent_flags::paused) && !(flags & lt::torrent_flags::auto_managed) && !t->leavingOnly) {   // [readd-617] r5; [crashlie-618] r2m flags after the hold
            t->pauseAfterCheck = !(t->holdAuto && !whyNotRun(*t, Ask::Note));   // from the queue: back there, not paused
            bookForgetWritten(*t);   // [i77-618] its pieces are counted again
            if (!joined) t->h.force_recheck();   // [crashlie-618] r2
            runNow(*t, "a check", Ask::Check);
        } else {
            bookForgetWritten(*t);   // [i77-618] its pieces are counted again
            if (!joined) t->h.force_recheck();   // [crashlie-618] r2
        }
        if (joined) qCInfo(lcBt) << "torrent" << t->id.left(8) << "a check of its files runs or is planned already: the one asked for is that one";
        t->finishedReported = false;
    }
}

// [after-files] Unwanted files of a finished torrent off the disk. libtorrent 2.1.3 has no way to move a file it no longer
// wants into its part file (mmap_storage / pread_storage set_file_priority: "this is not implemented yet", the file is
// used as it is when it exists). So: the pieces a file shares with wanted files are read (read_piece), libtorrent closes
// its files (flush_cache), the engine deletes the files it may (dropReleased, then dropFilesDone; nothing is deleted
// here), a check makes libtorrent forget every piece it had of it and look at the files
// anew (initialize: a missing unwanted file is kept in the part file from then on), and the shared pieces are written
// again (add_piece): their part of the gone file lands in the part file, the wanted files are complete and seeded as
// before. If a write fails, libtorrent fetches those pieces from peers as any missing piece; it never announces a piece
// it does not hold, the check saw to that. A file is never released before its shared pieces are in memory
void Worker::dropFiles(const QString &id, const QList<int> &files)
{
    Torrent *t = find(id);
    if (defer(t, [this, id, files] { dropFiles(id, files); }))
        return;
    if (!t || !t->inSession || !t->ti || t->removing || t->renaming || t->naming > 0 || !t->rec.seededPath.isEmpty())
        return;
    if (t->drop.step == Torrent::Drop::Released) {   // the engine asks again (it started again): the same files
        postFor(*t, [sink = m_sink, snaps = QList<TorrentSnapshot>{makeSnapshot(*t)}] { sink->wSnapshots(snaps); });
        return;
    }
    if (t->drop.step != Torrent::Drop::None || t->swap.step != Torrent::Swap::None) {   // [frag-611] or a drop while it runs
        qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "drops files already: asked again later";
        QTimer::singleShot(5000, this, [this, id, files, gen = t->gen] {
            if (Torrent *x = find(id); x && x->gen == gen)   // [readd-617] not a new add of the id
                dropFiles(id, files);
        });
        return;
    }
    // [drop-616] test seam: the worker takes the ask up this much later (busy), and no snapshot shows it until then
    if (const int late = qEnvironmentVariableIntValue("MX_TEST_DROP_ASK_LATE_MS"); Q_UNLIKELY(late > 0) && !std::exchange(t->drop.late, true)) {
        qCWarning(lcBt).noquote() << "MX_TEST_DROP_ASK_LATE_MS: torrent" << id.left(8) << "takes the drop up" << late << "ms later";
        QTimer::singleShot(late, this, [this, id, files] { dropFiles(id, files); });
        return;
    }
    const lt::file_storage &fs = t->ti->layout();
    // the wish as it was given (libtorrent reports a new one only once its disk job ran)
    const std::vector<lt::download_priority_t> prio = t->filePrio.empty() ? t->h.get_file_priorities() : t->filePrio;
    const lt::torrent_status st = t->h.status(lt::torrent_handle::query_pieces | lt::torrent_handle::query_save_path);
    const std::string save = st.save_path.empty() ? t->rec.savePath.toStdString() : st.save_path;
    if (!st.is_finished || !reallyFinished(*t)) {
        // [frag-611] while it runs (bt_drop.cpp): only when the drop can be done now; else the answer is "nothing now"
        // and the files go at the completion
        QList<int> going;
        for (int i : files)
            if (i >= 0 && i < fs.num_files() && !fs.pad_file_at(lt::file_index_t(i)) && std::size_t(i) < prio.size()
                && prio[std::size_t(i)] == lt::dont_download && QFileInfo(QString::fromStdString(diskPath(fs, t->rec.names, lt::file_index_t(i), save))).isFile())
                going << i;
        const QString no = going.isEmpty() ? QStringLiteral("no such file on the disk") : swapRefusal(*t, st);
        if (!no.isEmpty() || !startSwap(*t, going, st, save)) {
            if (!no.isEmpty())
                qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "unwanted files not dropped while it runs:" << no;
            t->lastDropSerial = newDropSerial();
            postFor(*t, [sink = m_sink, snaps = QList<TorrentSnapshot>{makeSnapshot(*t)}] { sink->wSnapshots(snaps); });
        }
        return;
    }
    QSet<int> going;
    for (int i : files)
        if (i >= 0 && i < fs.num_files() && !fs.pad_file_at(lt::file_index_t(i)) && std::size_t(i) < prio.size()
            && prio[std::size_t(i)] == lt::dont_download && QFileInfo(QString::fromStdString(diskPath(fs, t->rec.names, lt::file_index_t(i), save))).isFile())
            going.insert(i);
    if (going.isEmpty()) {   // [drop-612] answered "nothing now": the engine would wait for this drop for 10 minutes
        qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "unwanted files not dropped: no such file on the disk";
        t->lastDropSerial = newDropSerial();
        postFor(*t, [sink = m_sink, snaps = QList<TorrentSnapshot>{makeSnapshot(*t)}] { sink->wSnapshots(snaps); });
        return;
    }
    auto had = [&](int p) { return p >= 0 && p < int(st.pieces.size()) && st.pieces[lt::piece_index_t(p)]; };
    Torrent::Drop d;
    d.step = Torrent::Drop::Reading;
    for (int i : std::as_const(going)) {
        d.files << i;
        const lt::file_index_t fi(i);
        if (fs.file_size(fi) <= 0)
            continue;
        const int a = static_cast<int>(fs.map_file(fi, 0, 1).piece);
        const int b = static_cast<int>(fs.map_file(fi, fs.file_size(fi) - 1, 1).piece);
        for (int p = a; p <= b && !d.recheck; ++p)
            d.recheck = had(p);
        // [after2] every had piece across an edge of the file is read: its slice is what the file must hold there
        const qint64 off = fs.file_offset(fi), end = off + fs.file_size(fi);
        for (int p = a; p <= b; ++p) {
            const qint64 ps = qint64(p) * fs.piece_length(), pe = ps + fs.piece_size(lt::piece_index_t(p));
            if (!had(p) || (ps >= off && pe <= end))
                continue;
            d.edges.emplace(p, std::vector<char>());
        }
        for (int p : {a, b}) {
            if (!had(p) || d.readd.count(p))
                continue;
            // a piece that holds bytes of a file that stays wanted
            bool shared = false;
            for (const lt::file_slice &sl : fs.map_block(lt::piece_index_t(p), 0, fs.piece_size(lt::piece_index_t(p)))) {
                const int f = static_cast<int>(sl.file_index);
                if (!fs.pad_file_at(sl.file_index) && !going.contains(f) && std::size_t(f) < prio.size() && prio[std::size_t(f)] != lt::dont_download)
                    shared = true;
            }
            if (shared) {
                d.edges.emplace(p, std::vector<char>());
                d.readd.insert(p);
            }
        }
    }
    std::sort(d.files.begin(), d.files.end());
    t->drop = d;
    qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "drops" << d.files.size() << "unwanted files," << int(d.readd.size()) << "pieces shared with wanted files kept";
    if (d.edges.empty()) {
        t->drop.step = Torrent::Drop::Flushing;
        flushAndSettle(*t);   // [flush-1] [frag-611] the files being written are looked at after it too
        t->drop.flushAt = t->flushesAsked;
        return;
    }
    for (const auto &e : t->drop.edges)
        t->h.read_piece(lt::piece_index_t(e.first));
}

// the files are closed (cache_flushed_alert): the engine is told (the snapshot's dropReleased) and deletes what it may
void Worker::dropReleased(Torrent &t)
{
    t.drop.step = Torrent::Drop::Released;
    t.lastDropSerial = newDropSerial();   // [frag-611]
    // [after2] what libtorrent holds of each file now that they are closed: the pieces it has, by hash or by bytes
    const lt::file_storage &fs = t.ti->layout();
    // [frag-611] the blocks libtorrent wrote of pieces it does not have yet (written: the flush that released the files
    // waited for every write; the queue is taken before the status, a piece that is complete meanwhile is in both and
    // counted as had)
    std::vector<lt::partial_piece_info> queue;
    t.h.get_download_queue(queue);
    const lt::torrent_status st = t.h.status(lt::torrent_handle::query_pieces);
    std::map<int, std::vector<std::pair<qint64, qint64>>> written;   // piece -> [start, end) in the torrent
    for (const lt::partial_piece_info &pp : queue) {
        const int p = static_cast<int>(pp.piece_index);
        const qint64 ps = qint64(p) * fs.piece_length(), pe = ps + fs.piece_size(pp.piece_index);
        for (int b = 0; b < pp.blocks_in_piece; ++b) {
            const auto state = pp.blocks[b].state;
            if (state != lt::block_info::finished && state != lt::block_info::writing)
                continue;
            const qint64 bs = ps + qint64(b) * lt::default_block_size, be = qMin(pe, bs + lt::default_block_size);
            auto &v = written[p];
            if (!v.empty() && v.back().second == bs)
                v.back().second = be;
            else
                v.emplace_back(bs, be);
        }
    }
    t.drop.content.clear();
    // [frag-611] the last look before the release (the flush that released the files waited for every write)
    for (int i : std::as_const(t.drop.files))
        lookOrigin(t, i, Look::Rule);
    if (std::exchange(t.notesDirty, false))
        persistRecord(t);
    for (int i : std::as_const(t.drop.files)) {
        TorrentFileContent c;
        c.index = i;
        c.known = true;
        if (t.rec.absent.contains(i))
            c.origin = t.rec.origins.value(i);
        const lt::file_index_t fi(i);
        const qint64 off = fs.file_offset(fi), size = fs.file_size(fi), end = off + size;
        if (size > 0) {
            const int a = static_cast<int>(fs.map_file(fi, 0, 1).piece);
            const int b = static_cast<int>(fs.map_file(fi, size - 1, 1).piece);
            for (int p = a; p <= b; ++p) {
                if (p >= int(st.pieces.size()) || !st.pieces[lt::piece_index_t(p)]) {
                    // not had: the file must be zero there, but for the blocks libtorrent wrote of it
                    const auto w = written.find(p);
                    if (w == written.end())
                        continue;
                    for (const auto &r : w->second) {
                        const qint64 from = qMax(r.first, off), to = qMin(r.second, end);
                        if (from >= to)
                            continue;
                        TorrentContentPart part;
                        part.offset = from - off;
                        part.length = to - from;
                        part.written = true;
                        if (!c.parts.isEmpty() && c.parts.back().written && c.parts.back().offset + c.parts.back().length == part.offset)
                            c.parts.back().length += part.length;
                        else
                            c.parts << part;
                    }
                    continue;
                }
                const qint64 ps = qint64(p) * fs.piece_length(), pe = ps + fs.piece_size(lt::piece_index_t(p));
                TorrentContentPart part;
                part.offset = qMax(ps, off) - off;
                part.length = qMin(pe, end) - qMax(ps, off);
                if (ps >= off && pe <= end) {
                    if (!t.ti->v1()) {
                        c.known = false;
                        break;
                    }
                    const lt::sha1_hash h = t.ti->hash_for_piece(lt::piece_index_t(p));
                    part.sha1 = QByteArray(reinterpret_cast<const char *>(h.data()), int(h.size()));
                } else {
                    const auto e = t.drop.edges.find(p);
                    if (!t.drop.verified.count(p) || e == t.drop.edges.end() || qint64(e->second.size()) < pe - ps) {
                        c.known = false;
                        break;
                    }
                    part.bytes = QByteArray(e->second.data() + (qMax(ps, off) - ps), int(part.length));
                }
                c.parts << part;
            }
        }
        t.drop.content << c;
    }
    qint64 blockBytes = 0;   // [frag-611]
    int withOrigin = 0;
    for (const TorrentFileContent &c : std::as_const(t.drop.content)) {
        withOrigin += c.origin.isEmpty() ? 0 : 1;
        for (const TorrentContentPart &cp : c.parts)
            blockBytes += cp.written ? cp.length : 0;
    }
    qCInfo(lcBt).noquote() << "torrent" << t.id.left(8) << "unwanted files closed for the engine to delete:" << t.drop.files.size()
                           << "(" << withOrigin << "made by libtorrent," << blockBytes << "bytes in blocks of pieces it does not have )";
    postFor(t, [sink = m_sink, snaps = QList<TorrentSnapshot>{makeSnapshot(t)}] { sink->wSnapshots(snaps); });
}

// the engine has deleted what it may: a check if anything of them went that libtorrent had, then the kept pieces
void Worker::dropFilesDone(const QString &id, bool removed)
{
    Torrent *t = find(id);
    if (t && t->swap.step == Torrent::Swap::Released) {   // [frag-611]
        swapFilesDone(*t, removed);
        return;
    }
    if (!t || t->drop.step != Torrent::Drop::Released)
        return;
    qCInfo(lcBt).noquote() << "torrent" << id.left(8) << "unwanted files" << (removed ? "went:" : "stay:") << t->drop.files.size();
    if (!removed || !t->drop.recheck) {
        t->drop = {};
        postFor(*t, [sink = m_sink, snaps = QList<TorrentSnapshot>{makeSnapshot(*t)}] { sink->wSnapshots(snaps); });
        return;
    }
    t->drop.step = Torrent::Drop::Checking;
    recheck(t->id);
}

void Worker::moveStorage(const QString &id, const QString &dir)
{
    Torrent *t = find(id);
    if (swapDefer(t, [this, id, dir] { moveStorage(id, dir); }))   // [frag-611] D4: after the drop
        return;
    if (defer(t, [this, id, dir] { moveStorage(id, dir); }))
        return;
    if (deferNames(t, [this, id, dir] { moveStorage(id, dir); }))   // [iss-12] once its names are decided
        return;
    if (t && t->renaming) {   // [iss-12] refused while its files move (the facade refuses it too)
        postFor(*t, [sink = m_sink, id, dir] {
            sink->wStorageMoved(id, dir, false, MX_TR("its files are being renamed now; move it in a moment"));
        });
        return;
    }
    if (!t || !t->inSession) {
        post([sink = m_sink, id, dir] { sink->wStorageMoved(id, dir, false, MX_TR("unknown torrent")); });
        return;
    }
    if (t->cut && t->cut->waiting) {   // [net-611] a cut move waits for the drive it left (the engine refuses it too)
        qCInfo(lcBt) << "torrent" << id.left(8) << "not moved: a move a stop cut waits for the drive it left";
        postFor(*t, [sink = m_sink, id, why = t->cut->why] { sink->wStorageMoved(id, QString(), false, why); });
        return;
    }
    for (int i : t->rec.origins.keys())   // [frag-611] before OctoMX moves them (the move changes them too)
        lookOrigin(*t, i, Look::Rule);
    t->notesDirty = false;   // written with the record below
    // [net-611] what is in the folder it goes to now, and what is to arrive there. A file there that a move to the same
    // folder put there before (a move again after a cut one: movedHere by the notes of that move) is carried over and
    // used; any other file there is another file: libtorrent refuses the move then (fail_if_exist), nothing of it is
    // written into. Every other file is noted with the identity of the file it leaves (a rename keeps it)
    const bool again = !t->rec.movingTo.isEmpty() && QDir::cleanPath(t->rec.movingTo) == QDir::cleanPath(dir);
    QMap<int, QVariantMap> own;
    int carried = 0, other = 0;
    if (t->ti && t->ti->is_valid()) {
        const lt::file_storage &fs = t->ti->layout();
        const std::string from = t->haveStatus && !t->st.save_path.empty() ? t->st.save_path : t->rec.savePath.toStdString();
        for (const lt::file_index_t i : fs.file_range()) {
            if (fs.pad_file_at(i) || fs.file_absolute_path(i))
                continue;
            const QString there = QString::fromStdString(diskPath(fs, t->rec.names, i, dir.toStdString()));
            const QFileInfo fi(there);
            if (fi.exists() || fi.isSymLink()) {
                if (again && movedHere(t->rec, static_cast<int>(i), there, fs.file_size(i))) {
                    own.insert(static_cast<int>(i), mx::fileIdentityOf(there).toVariant());
                    ++carried;
                } else {
                    ++other;
                }
                continue;
            }
            own.insert(static_cast<int>(i), mx::fileIdentityOf(QString::fromStdString(diskPath(fs, t->rec.names, i, from))).toVariant());
        }
    }
    // [del-611] where it goes is on the disk before a file moves: a stop in the middle is settled at the next start
    t->rec.movingTo = dir;
    t->rec.movingSince = QDateTime::currentMSecsSinceEpoch();   // [net-611] the system's clock, as the birth times
    t->rec.movingOwn = own;
    {   // [net-611] the drive it leaves (a seam for the tests: a drive that is not mounted)
        const QString seam = qEnvironmentVariable("MX_BT_TEST_MOVE_FROM_ROOT");
        const std::string from = t->haveStatus && !t->st.save_path.empty() ? t->st.save_path : t->rec.savePath.toStdString();
        t->rec.movingFromRoot = !seam.isEmpty() ? seam : storageRootOf(QString::fromStdString(from));
    }
    // [btaway-618] round 6: the drive it goes to, when its folder is there (the folder's own drive: also a drive's root)
    t->rec.movingToRoot = QFileInfo(dir).isDir() ? storageRootOf(dir + QStringLiteral("/.")) : QString();
    persistRecord(*t);
    if (carried > 0)
        qCInfo(lcBt) << "torrent" << id.left(8) << "is moved again:" << carried << "files a move before put there are used,"
                     << other << "other files are there";
    bookForgetWritten(*t);   // [i77-618] counted in its new place
    t->h.move_storage(dir.toStdString(), carried > 0 && other == 0 ? lt::move_flags_t::dont_replace : lt::move_flags_t::fail_if_exist);
}

// [net-611] the file at `path` in the folder a move goes to is the move's own: it was not there when the move began
// (Record::movingOwn), it is a plain file (no link), and either it is the file noted for it (the same volume and inode,
// and the same birth time where there is one, else the same size: moved there by a rename, or put there by a move to
// the same folder before) or the move made it: born (the system's birth time) at or after the time the move began, of
// the torrent's size for it (libtorrent's copy has its full size before a byte is copied). Without a birth time a copy
// is not proven: a file the user put there meanwhile could not be told from it. A file of the user's that was made
// before the move began and put there by a rename afterwards keeps its birth time: not the move's
bool Worker::movedHere(const Record &rec, int index, const QString &path, qint64 torrentSize)
{
    const auto it = rec.movingOwn.constFind(index);
    if (it == rec.movingOwn.cend() || rec.movingSince <= 0)
        return false;
    const QFileInfo fi(path);
    if (fi.isSymLink() || !fi.isFile())
        return false;
    const mx::FileIdentity now = mx::fileIdentityOf(path);
    if (!now.known)
        return false;
    const mx::FileIdentity noted = mx::FileIdentity::restrictingFromVariant(it.value());
    if (noted.known && noted.volume == now.volume && noted.id == now.id
        && (noted.birth != 0 && now.birth != 0 ? noted.birth == now.birth : noted.size == now.size))
        return true;
    if (now.birth == 0 || now.size != torrentSize)
        return false;
#if defined(Q_OS_WIN)
    const qint64 bornMs = now.birth / 10000 - 11644473600000LL;   // 100 ns since 1601
#else
    const qint64 bornMs = now.birth / 1000000;   // ns since 1970
#endif
    // the system stamps a birth with a coarse clock (Linux: the last tick, up to 10 ms behind; Windows: about 16 ms; FAT:
    // 10 ms, or 2 s) while the start of the move was read from a fine one: a copy made at once can look older by that
    constexpr qint64 kBirthSlackMs = 2000;
    return bornMs >= rec.movingSince - kBirthSlackMs;
}

// [net-611] what the engine is to do about a cut move (TorrentSnapshot::cut*)
void Worker::putCut(const Torrent &t, TorrentSnapshot &s)
{
    if (!t.cut)
        return;
    s.cutMoveTo = t.cut->to;
    s.cutCopies = t.cut->copies;
    s.cutCopyIds = t.cut->copyIds;
    s.cutWithheld = t.cut->withheld;
    s.cutWhy = t.cut->why;
    s.cutCopyFrom = t.cut->copyFrom;
    s.cutWaiting = t.cut->waiting;
}

// [net-611] the engine took up a cut move and leaves the torrent where it is: the move is forgotten
void Worker::cutMoveSettled(const QString &id)
{
    Torrent *t = find(id);
    if (!t)
        return;
    t->cut.reset();
    if (t->rec.movingTo.isEmpty() && !t->rec.fullCheck)
        return;
    t->rec.movingTo.clear();
    t->rec.movingSince = 0;
    t->rec.movingOwn.clear();
    t->rec.fullCheck = false;   // it stays where its files are
    persistRecord(*t);
    qCInfo(lcBt) << "torrent" << id.left(8) << "stays where it is: the move a stop cut is given up";
}

// [del-611] A move of its files that a stop cut (Record::movingTo, written before it began). Each file is in the folder
// it left or in the one it went to: libtorrent renames file by file on one drive; across drives it copies them all
// first and deletes the sources only at the end, a copy cut in the middle leaves the file in both, its full size with
// zeros where it was not copied yet.
// [net-611] A file in the new folder counts only when it is the move's own (movedHere: noted absent when the move began,
// and moved there by a rename or made by the move after it began); any other file there is a clash as in an ordinary
// move: it stays as it is and nothing is written into it.
//   none in the new folder: the move had not begun, it is done again now
//   every file there is the move's own and none is in the old folder: the move was done (the stop came before its end
//     was written down): the torrent is added there
//   every file there is the move's own, none in both: the rest is moved (the moved ones are used)
//   every file there is the move's own, some in both (copies, maybe cut): the engine deletes the copies (its rules) and
//     asks for the move again; until then it stays in the old folder
//   a file there is not the move's own: nothing is touched, it stays in the old folder, the files the move may have
//     made there are never offered (the engine withholds them) and the row says why
// Wherever it ends in the new folder, its files are checked in full there before it counts as finished (Record::fullCheck):
// libtorrent's resume data claims pieces by the sizes of the files, and a cut copy has the full size
void Worker::settleCutMove(Torrent &t, lt::add_torrent_params &atp)
{
    const QString to = t.rec.movingTo;
    if (to.isEmpty()) {
        if (t.rec.fullCheck) {   // [net-611] a full check at the new place that a stop cut: from the start again
            if (!t.rec.savePath.isEmpty())   // written when the move ended; its resume data may be of before
                atp.save_path = t.rec.savePath.toStdString();
            atp.have_pieces.clear();
            atp.verified_pieces.clear();
            atp.unfinished_pieces.clear();
            atp.flags &= ~lt::torrent_flags::seed_mode;
            t.replayed.clear();
            t.resumeTrusted = false;
            t.syncAll = true;
            t.fullCheckRunning = true;
            qCInfo(lcBt) << "torrent" << t.id.left(8) << "is checked in full where it was moved to";
        }
        return;
    }
    const QString from = atp.save_path.empty() ? t.rec.savePath : qs(atp.save_path);
    int atOld = 0, atNew = 0, both = 0, ownAtNew = 0, oldGone = 0, counted = 0;
    QStringList copies, withheld, copyFrom;
    QList<QVariantMap> copyIds;
    if (atp.ti && atp.ti->is_valid()) {
        const lt::file_storage &fs = atp.ti->layout();
        for (const lt::file_index_t i : fs.file_range()) {
            if (fs.pad_file_at(i) || fs.file_absolute_path(i))
                continue;
            const auto r = atp.renamed_files.find(i);
            const QString rel = QDir::fromNativeSeparators(qs(r != atp.renamed_files.end() ? r->second : fs.file_path(i)));
            const QString oldPath = QDir::cleanPath(QDir(from).filePath(rel)), newPath = QDir::cleanPath(QDir(to).filePath(rel));
            const QFileInfo oi(oldPath), ni(newPath);
            const bool o = oi.exists() || oi.isSymLink(), n = ni.exists() || ni.isSymLink();
            const int index = static_cast<int>(i);
            bool own = n && movedHere(t.rec, index, newPath, fs.file_size(i));
            if (own && o) {   // a copy: another file than the one it was made of (a hard link to it is no copy)
                const mx::FileIdentity a = mx::fileIdentityOf(oldPath), b = mx::fileIdentityOf(newPath);
                own = a.known && b.known && (a.volume != b.volume || a.id != b.id);
            }
            ++counted;
            atOld += o;
            atNew += n;
            // [net-611] gone from the folder it left: that folder's drive is there and the file not (its noted drive;
            // without a note nothing is told)
            if (!o && !t.rec.movingFromRoot.isEmpty() && fileFate(oldPath, -1, 0, t.rec.movingFromRoot) == FileFate::Deleted)
                ++oldGone;
            both += o && n;
            ownAtNew += own;
            if (n && t.rec.movingOwn.contains(index))   // not there when the move began: maybe its copy
                withheld << newPath;
            if (own && o) {
                copies << newPath;
                copyIds << mx::fileIdentityOf(newPath).toVariant();
                copyFrom << oldPath;
            }
        }
    }
    const QString id = t.id;
    if (counted - atOld > oldGone) {
        // [net-611] files are missing from the folder it left and its drive cannot be told to be there (away, another
        // drive at its place, or no drive noted): libtorrent deletes the sources only after all copies, so whether the
        // move ended cannot be told. Nothing is decided: it stays (paused) where it was, the files the move may have
        // made in the new folder are never offered, and a later start settles it
        qCWarning(lcBt) << "torrent" << id.left(8) << "a stop cut a move of its files, and the drive of" << userText(from)
                        << "is not there: it waits there, paused;" << withheld.size() << "files in" << userText(to) << "are not shared";
        //: Transfers: why a download waits (a stop cut a Change Destination, and the drive of the folder it was moved
        //: from is not there now). %1 the folder it was moved from, %2 the folder it was moved to
        const QString why = MX_TR("OctoMX was closed while its files were being moved, and the drive of %1 is not connected. "
                                  "Connect it and start OctoMX again: the move goes on then. Until then the files in %2 are not shared.")
                                .arg(QDir::toNativeSeparators(from), QDir::toNativeSeparators(to));
        Torrent::Cut c{to, {}, {}, withheld, why};
        c.waiting = true;
        t.cut = c;
        t.rec.fullCheck = false;
        atp.flags = (atp.flags | lt::torrent_flags::paused) & ~lt::torrent_flags::auto_managed;
        persistRecord(t);
        return;
    }
    // [btaway-618] round 6: the move had not begun and the drive it goes to is away (the mount point's own folder, or
    // nothing at that place): it waits where it is, paused, as for the drive it leaves; nothing is made there. The folder
    // gone from a drive that is there: the move makes it, as before
    if (atNew == 0 && !t.rec.movingToRoot.isEmpty()
        && mx::notedDriveGone(t.rec.movingToRoot, QFileInfo(to).isDir() ? storageRootOf(to + QStringLiteral("/.")) : storageRootOf(to))) {
        qCWarning(lcBt) << "torrent" << id.left(8) << "a stop came before a move of its files began, and the drive of" << userText(to)
                        << "is not there: it waits in" << userText(from) << ", paused";
        // (the text of the drive it leaves, with the two folders the other way round: true as it is)
        const QString why = MX_TR("OctoMX was closed while its files were being moved, and the drive of %1 is not connected. "
                                  "Connect it and start OctoMX again: the move goes on then. Until then the files in %2 are not shared.")
                                .arg(QDir::toNativeSeparators(to), QDir::toNativeSeparators(from));
        Torrent::Cut c{to, {}, {}, withheld, why};
        c.waiting = true;
        t.cut = c;
        t.rec.fullCheck = false;
        atp.flags = (atp.flags | lt::torrent_flags::paused) & ~lt::torrent_flags::auto_managed;
        persistRecord(t);
        return;
    }
    if (atNew == 0) {
        qCInfo(lcBt) << "torrent" << id.left(8) << "a stop came before a move of its files began: it is moved now";
        t.cut = Torrent::Cut{to, {}, {}, {}, {}};
        t.rec.fullCheck = true;
        moveStorage(id, to);   // once it is in the session
    } else if (ownAtNew == atNew && atOld == 0) {
        atp.save_path = to.toStdString();
        t.rec.savePath = to;
        t.rec.movingTo.clear();
        t.rec.movingSince = 0;
        t.rec.movingOwn.clear();
        t.rec.fullCheck = true;
        qCInfo(lcBt) << "torrent" << id.left(8) << "a stop came at the end of a move of its files: it is in" << userText(to)
                     << "now, checked in full there";
        postFor(t, [sink = m_sink, id, to] { sink->wStorageMoved(id, to, true, QString()); });
        settleCutMove(t, atp);   // the full check (movingTo is clear now)
    } else if (ownAtNew == atNew && both == 0) {
        qCInfo(lcBt) << "torrent" << id.left(8) << "a stop cut a move of its files:" << atNew << "are in" << userText(to) << "," << atOld
                     << "are moved now";
        t.cut = Torrent::Cut{to, {}, {}, {}, {}};
        t.rec.fullCheck = true;
        moveStorage(id, to);   // the files the move put there are used (movedHere)
    } else if (ownAtNew == atNew) {
        qCInfo(lcBt) << "torrent" << id.left(8) << "a stop cut a move of its files:" << both << "are in both folders, the copies in"
                     << userText(to) << "are the move's own: the engine deletes them, then it is moved again";
        t.cut = Torrent::Cut{to, copies, copyIds, {}, {}};
        t.cut->copyFrom = copyFrom;
        t.rec.fullCheck = true;
    } else {
        qCWarning(lcBt) << "torrent" << id.left(8) << "a stop cut a move of its files:" << (atNew - ownAtNew) << "of the files in"
                        << userText(to) << "cannot be told to be the move's own: it stays in" << userText(from) << "," << withheld.size()
                        << "files there are not shared";
        //: Transfers: why a Change Destination did not end (a stop cut the move, at the next start). %1 the folder it went
        //: to, %2 the folder it stays in
        const QString why = MX_TR("OctoMX was closed while its files were being moved to %1, and some files there cannot be told "
                                  "to be the move's own: it stays in %2, and the files the move may have made there are not shared")
                                .arg(QDir::toNativeSeparators(to), QDir::toNativeSeparators(from));
        t.cut = Torrent::Cut{to, {}, {}, withheld, why};
        t.rec.fullCheck = false;
    }
    persistRecord(t);
}

// [safe-1] flush_cache is a job that waits for every write of the torrent that was queued before
// it; cache_flushed_alert follows
void Worker::flush(const QString &id)
{
    Torrent *t = find(id);
    if (defer(t, [this, id] { flush(id); }))
        return;
    if (t && !t->inSession) {
        postFor(*t, [sink = m_sink, id] { sink->wFlushed(id); });   // [readd-617]
        return;
    }
    if (!t) {
        post([sink = m_sink, id] { sink->wFlushed(id); });
        return;
    }
    askFlush(*t);
    // [flush-1] its own answer, not one of a flush asked before it. Asked again while it waits: the first mark stays, so
    // that an answer libtorrent lost (its alert queue was full) is made up for by the next one, and never too early
    if (t->engineFlushAt == 0)
        t->engineFlushAt = t->flushesAsked;
}

void Worker::reannounce(const QString &id)
{
    Torrent *t = find(id);
    if (defer(t, [this, id] { reannounce(id); }))
        return;
    if (!t || !t->inSession)
        return;
    t->h.force_reannounce(0, -1, lt::torrent_handle::ignore_min_interval);
    if (m_online && m_cfg.dht)
        t->h.force_dht_announce();
}

// [iss-51] Force Reannounce (Transfers): every tracker and the DHT now, but a tracker only once the minimum interval it
// asked for is over (libtorrent's force_reannounce without ignore_min_interval waits for it); what was done goes back
void Worker::announceNow(const QString &id)
{
    Torrent *t = find(id);
    if (defer(t, [this, id] { announceNow(id); }))
        return;
    AnnounceResult r;
    if (t && t->inSession && !t->removing) {
        r.found = true;
        const lt::torrent_status st = t->h.status({});
        r.paused = bool(st.flags & lt::torrent_flags::paused);
        r.isPrivate = t->ti && t->ti->priv();
        if (!r.paused) {
            const auto now = lt::clock_type::now();
            for (const lt::announce_entry &e : t->h.trackers()) {
                bool any = false, later = false;
                lt::time_point32 soonest = (lt::time_point32::max)();
                for (const lt::announce_endpoint &ep : e.endpoints) {
                    if (!ep.enabled)
                        continue;
                    for (const lt::announce_infohash &ih : ep.info_hashes) {
                        any = true;
                        if (ih.min_announce > now) {
                            later = true;
                            soonest = std::min(soonest, ih.min_announce);
                        }
                    }
                }
                if (!any)
                    continue;
                if (later) {
                    ++r.trackersLater;
                    const qint64 ms = std::chrono::duration_cast<std::chrono::milliseconds>(soonest - now).count();
                    r.laterMs = r.laterMs > 0 ? std::min(r.laterMs, ms) : ms;
                } else {
                    ++r.trackersNow;
                }
            }
            t->h.force_reannounce(0, -1);
            if (m_online && m_cfg.dht && !r.isPrivate) {
                t->h.force_dht_announce();
                r.dht = true;
            }
        }
    }
    qCInfo(lcBt) << "force reannounce" << id.left(8) << ": trackers now" << r.trackersNow << ", later" << r.trackersLater
                 << ", DHT" << r.dht << (r.paused ? ", paused" : "");
    post([sink = m_sink, id, r] { sink->wAnnounced(id, r); });
}

lt::download_priority_t Worker::naturalPiecePriority(const Torrent &t, int piece) const
{
    if (!t.ti)
        return lt::default_priority;
    if (t.swap.step != Torrent::Swap::None && t.swap.touch.count(piece))   // [frag-611] held while files are dropped
        return lt::dont_download;
    const lt::file_storage &fs = t.ti->layout();
    const std::vector<lt::file_slice> slices = fs.map_block(lt::piece_index_t(piece), 0, fs.piece_size(lt::piece_index_t(piece)));
    std::uint8_t best = 0;
    for (const lt::file_slice &s : slices) {
        if (fs.pad_file_at(s.file_index) || s.size == 0)
            continue;
        const std::size_t fi = std::size_t(static_cast<int>(s.file_index));
        const std::uint8_t p = fi < t.filePrio.size() ? static_cast<std::uint8_t>(t.filePrio[fi])
                                                      : static_cast<std::uint8_t>(lt::default_priority);
        best = std::max(best, p);
    }
    // [dl-1] first and last pieces first: the band pieces of wanted files go to the top
    if (best > 0 && t.firstLast && t.bandPieces.count(piece))
        best = static_cast<std::uint8_t>(lt::top_priority);
    // [str-1] streaming: the pieces a player waits for at the top; restrict: nothing else
    if (t.streamOn) {
        if (t.streamPieces.count(piece))
            return best > 0 ? lt::top_priority : lt::dont_download;
        if (t.streamRestrict)
            return lt::dont_download;
    }
    return lt::download_priority_t(best);
}

// [dl-1] qBittorrent's "Download first and last pieces first", per wanted file: the pieces covering
// the head and the tail band (mx::order: 1 % of the file, at least 4 MiB, at most a quarter) get the
// top priority; with the flag off they go back to the file's priority. Reserved pieces stay reserved.
void Worker::applyFirstLast(Torrent &t)
{
    if (!t.inSession || !t.ti)
        return;
    const lt::file_storage &fs = t.ti->layout();
    std::set<int> band;
    if (t.firstLast) {
        const qint64 L = fs.piece_length();
        for (int i = 0; i < fs.num_files(); ++i) {
            const lt::file_index_t fi(i);
            if (fs.pad_file_at(fi) || fs.file_size(fi) <= 0)
                continue;
            if (std::size_t(i) < t.filePrio.size() && t.filePrio[std::size_t(i)] == lt::dont_download)
                continue;
            const qint64 off = fs.file_offset(fi), len = fs.file_size(fi), end = off + len;
            const qint64 he = off + mx::order::headBandBytes(len), ts = end - mx::order::tailBandBytes(len);
            for (qint64 p = off / L; p <= (he - 1) / L; ++p) band.insert(int(p));
            for (qint64 p = ts / L; p <= (end - 1) / L; ++p) band.insert(int(p));
        }
    }
    std::set<int> touch = band;
    touch.insert(t.bandPieces.begin(), t.bandPieces.end());
    t.bandPieces = band;
    std::vector<std::pair<lt::piece_index_t, lt::download_priority_t>> v;
    for (int p : touch) {
        if (p < 0 || p >= t.ti->num_pieces() || t.reserved.count(p))
            continue;
        v.emplace_back(lt::piece_index_t(p), naturalPiecePriority(t, p));
    }
    if (!v.empty())
        t.h.prioritize_pieces(v);
}

void Worker::setOrder(const QString &id, bool sequential, bool firstLast)
{
    Torrent *t = find(id);
    if (defer(t, [this, id, sequential, firstLast] { setOrder(id, sequential, firstLast); }))
        return;
    if (deferNames(t, [this, id, sequential, firstLast] { setOrder(id, sequential, firstLast); }))   // [iss-12] once its names are decided
        return;
    if (!t || !t->inSession)
        return;
    const bool changed = t->seqOrder != sequential || t->firstLast != firstLast;
    t->seqOrder = sequential;
    t->firstLast = firstLast;
    if (sequential)
        t->h.set_flags(lt::torrent_flags::sequential_download);
    else
        t->h.unset_flags(lt::torrent_flags::sequential_download);
    applyFirstLast(*t);   // no metadata yet: onMetadata() applies it
    if (changed)
        qCInfo(lcBt).noquote() << "download order of" << id.left(8) << (sequential ? "sequential" : "normal")
                               << (firstLast ? "+ first and last pieces first" : "") << "(" << t->bandPieces.size() << "band pieces)";
}

// [str-1] streaming. mode 0: libtorrent's time-critical pieces (set_piece_deadline: requested from
// the fastest peers, re-requested from others when late) on top of the top priority; mode 1: the top
// priority only. With restrict every other piece gets priority 0 (nothing but what players read).
void Worker::setStream(const QString &id, const QList<QPair<int, int>> &pieces, bool restrict, int mode)
{
    Torrent *t = find(id);
    if (defer(t, [this, id, pieces, restrict, mode] { setStream(id, pieces, restrict, mode); }))
        return;
    if (deferNames(t, [this, id, pieces, restrict, mode] { setStream(id, pieces, restrict, mode); }))   // [iss-12] once its names are decided
        return;
    if (!t || !t->inSession || !t->ti)
        return;
    const int n = t->ti->num_pieces();
    std::set<int> want;
    for (const auto &p : pieces)
        if (p.first >= 0 && p.first < n)
            want.insert(p.first);
    const bool wasOn = t->streamOn, wasRestrict = t->streamRestrict;
    t->streamByCache = false;   // [ghost-618] r2 the engine decides it now
    const std::set<int> old = t->streamPieces;
    t->streamOn = !want.empty() || restrict;
    t->streamRestrict = restrict;
    t->streamPieces = want;
    const bool wasLtFinished = t->haveStatus && t->st.is_finished;
    // restrict: every piece, every time (a change of the file priorities by anyone resets libtorrent's
    // piece priorities; a piece left at its file priority would be fetched)
    if (restrict || wasOn != t->streamOn || wasRestrict != t->streamRestrict) {
        applyStreamPriorities(*t, true);
    } else {
        std::vector<std::pair<lt::piece_index_t, lt::download_priority_t>> v;
        std::set<int> touch = old;
        touch.insert(want.begin(), want.end());
        for (int p : touch)
            if (!t->reserved.count(p) && (old.count(p) != want.count(p)))
                v.emplace_back(lt::piece_index_t(p), naturalPiecePriority(*t, p));
        if (!v.empty())
            t->h.prioritize_pieces(v);
    }
    for (int p : old)
        if (!want.count(p))
            t->h.reset_piece_deadline(lt::piece_index_t(p));
    if (mode == 0)
        for (const auto &p : pieces)
            if (want.count(p.first) && !t->reserved.count(p.first) && !t->h.have_piece(lt::piece_index_t(p.first)))
                t->h.set_piece_deadline(lt::piece_index_t(p.first), qMax(0, p.second));
    if (wasOn != t->streamOn)
        qCInfo(lcBt).noquote() << "stream" << id.left(8) << (t->streamOn ? (restrict ? "on (only what players read)" : "on") : "off")
                               << "mode" << (mode == 0 ? "deadlines" : "priorities");
    t->st = t->h.status(kStatusFlags);
    t->haveStatus = true;
    if (wasLtFinished && !t->st.is_finished)
        wakeTorrent(*t);   // a finished torrent drops its seeds: get them back for the new pieces
    refreshSoon(id);
    applyStreamPeers();
}

// [str-1] A piece libtorrent reports as finished was verified from its memory (the blocks wait in
// the write queue); the file gets them a moment later, on a slow disk or a busy machine a long
// moment. Who reads the file itself (a stream) must wait for that: the piece is read back through
// libtorrent (read_piece, served from that queue or from the file) and compared with the bytes of
// the files, again and again until they are the same.
namespace {
constexpr int kOnDiskTries = 80;   // about 17 s
int onDiskRetryMs(int tries) { return qMin(250, 10 * tries); }
// test seams: the first look at every piece waits this long (ms), and this many looks at every
// piece find the file without it (a write that is late)
int onDiskTestDelayMs() { return qEnvironmentVariableIntValue("MX_BT_ONDISK_TEST_DELAY_MS"); }
int onDiskTestMisses() { return qEnvironmentVariableIntValue("MX_BT_ONDISK_TEST_MISSES"); }
} // namespace

void Worker::confirmOnDisk(const QString &id, const QList<int> &pieces)
{
    Torrent *t = find(id);
    if (defer(t, [this, id, pieces] { confirmOnDisk(id, pieces); }))
        return;
    if (!t || !t->inSession || !t->ti)
        return;
    const int n = t->ti->num_pieces();
    const qint64 now = m_clock.elapsed();
    for (int p : pieces) {
        if (p < 0 || p >= n)
            continue;
        auto it = t->onDiskAsk.find(p);
        if (it != t->onDiskAsk.end()) {
            // asked long ago and no answer (libtorrent drops alerts when its queue is full): again
            if (now - it->second.askedMs > 20000)
                readForOnDisk(id, p);
            continue;
        }
        if (t->h.have_piece(lt::piece_index_t(p)))
            askOnDisk(*t, p);
    }
}

void Worker::askOnDisk(Torrent &t, int piece)
{
    if (!t.inSession || !t.ti || t.onDiskAsk.count(piece))
        return;
    t.onDiskAsk[piece].askedMs = m_clock.elapsed();
    const int wait = onDiskTestDelayMs();
    if (wait <= 0) {
        t.h.read_piece(lt::piece_index_t(piece));
        return;
    }
    const QString id = t.id;
    QTimer::singleShot(wait, this, [this, id, piece] { readForOnDisk(id, piece); });
}

void Worker::readForOnDisk(const QString &id, int piece)
{
    Torrent *t = find(id);
    if (!t)
        return;
    auto it = t->onDiskAsk.find(piece);
    if (it == t->onDiskAsk.end())
        return;
    if (!t->inSession || t->removing) {
        t->onDiskAsk.erase(it);
        return;
    }
    it->second.askedMs = m_clock.elapsed();
    t->h.read_piece(lt::piece_index_t(piece));
}

// the part of the piece that lies in files libtorrent writes (a file that is not wanted keeps its
// share of a piece in the part file) is the same in those files
bool Worker::pieceIsInFiles(const Torrent &t, int piece, const char *data, int size) const
{
    if (!t.ti || !data || size <= 0)
        return false;
    const lt::file_storage &fs = t.ti->layout();
    const std::string save = t.haveStatus && !t.st.save_path.empty() ? t.st.save_path : t.rec.savePath.toStdString();
    const std::vector<lt::download_priority_t> prio = t.h.get_file_priorities();
    qint64 at = 0;
    for (const lt::file_slice &s : fs.map_block(lt::piece_index_t(piece), 0, size)) {
        const int fi = static_cast<int>(s.file_index);
        const bool skip = (fs.file_flags(s.file_index) & lt::file_storage::flag_pad_file)
                          || (fi < int(prio.size()) && prio[std::size_t(fi)] == lt::dont_download);
        if (!skip) {
            QFile f(QString::fromStdString(diskPath(fs, t.rec.names, s.file_index, save)));   // [iss-12]
            if (!f.open(QIODevice::ReadOnly | QIODevice::Unbuffered) || !f.seek(s.offset))
                return false;
            const QByteArray got = f.read(s.size);
            if (got.size() != s.size || std::memcmp(got.constData(), data + at, std::size_t(s.size)) != 0)
                return false;
        }
        at += s.size;
    }
    return at == size;
}

void Worker::applyStreamPriorities(Torrent &t, bool force)
{
    if (!t.inSession || !t.ti || (!t.streamOn && !force))
        return;
    const int n = t.ti->num_pieces();
    std::vector<lt::download_priority_t> v(static_cast<std::size_t>(n), lt::dont_download);
    for (int p = 0; p < n; ++p)
        v[std::size_t(p)] = t.reserved.count(p) ? lt::dont_download : naturalPiecePriority(t, p);
    t.h.prioritize_pieces(v);
}

void Worker::applyReservations(Torrent &t)
{
    swapApplyHolds(t);   // [frag-611] file priorities overwrite piece priorities: the holds of a drop too
    if (!t.inSession || !t.ti || t.reserved.empty())
        return;
    std::vector<std::pair<lt::piece_index_t, lt::download_priority_t>> v;
    for (int p : t.reserved)
        if (p >= 0 && p < t.ti->num_pieces())
            v.emplace_back(lt::piece_index_t(p), lt::dont_download);
    t.h.prioritize_pieces(v);
}

void Worker::reserve(const QString &id, const QList<int> &pieces, bool on)
{
    Torrent *t = find(id);
    if (defer(t, [this, id, pieces, on] { reserve(id, pieces, on); }))
        return;
    if (deferNames(t, [this, id, pieces, on] { reserve(id, pieces, on); }))   // [iss-12] once its names are decided
        return;
    if (!t)
        return;
    const int n = t->ti ? t->ti->num_pieces() : INT_MAX;
    std::vector<std::pair<lt::piece_index_t, lt::download_priority_t>> v;
    const bool hadReserved = !t->reserved.empty();
    for (int p : pieces) {
        if (p < 0 || p >= n)
            continue;
        if (on) {
            if (t->inSession && t->ti && t->h.have_piece(lt::piece_index_t(p)))
                continue;
            if (t->reserved.insert(p).second)
                v.emplace_back(lt::piece_index_t(p), lt::dont_download);
        } else if (t->reserved.erase(p)) {
            v.emplace_back(lt::piece_index_t(p), naturalPiecePriority(*t, p));
        }
    }
    if (hadReserved != !t->reserved.empty())
        applyStreamPeers();   // [rare-604] before the priorities: libtorrent applies both in this order
    if (!v.empty() && t->inSession && t->ti) {
        const bool wasLtFinished = t->haveStatus && t->st.is_finished;
        t->h.prioritize_pieces(v);
        t->st = t->h.status(kStatusFlags);
        t->haveStatus = true;
        if (wasLtFinished && !t->st.is_finished)
            wakeTorrent(*t);
        refreshSoon(id);
    }
}

void Worker::inject(const QString &id, int piece, const QByteArray &data)
{
    Torrent *t = find(id);
    auto fail = [&] {
        if (t)
            notePieces(*t).pieceFail << piece;
        else
            post([sink = m_sink, id, piece] { sink->wPieces(id, {}, {piece}); });
    };
    if (!t || !t->ti || t->removing) {
        fail();
        flushPieceEvents();
        return;
    }
    const lt::torrent_info &ti = *t->ti;
    if (piece < 0 || piece >= ti.num_pieces() || data.size() != ti.piece_size(lt::piece_index_t(piece))) {
        qCInfo(lcBt) << "inject" << id << piece << ": bad index or size" << data.size();
        fail();
        flushPieceEvents();
        return;
    }
    if (t->inSession && t->h.have_piece(lt::piece_index_t(piece))) {
        if (!t->unwritten.count(piece))
            notePieces(*t).pieceDone << piece;   // no-op, but settle the caller's bookkeeping
        flushPieceEvents();
        return;
    }
    if (ti.info_hashes().has_v1()) {
        lt::hasher h(data.constData(), data.size());
        if (h.final() != ti.hash_for_piece(lt::piece_index_t(piece))) {
            qCInfo(lcBt) << "inject" << id << piece << ": SHA-1 mismatch, rejected before writing";
            fail();
            flushPieceEvents();
            return;
        }
    }
    if (!t->inSession || t->renaming || isChecking(t->h.status({}).state)) {   // [iss-12] also while its files move
        t->held[piece] = data;
        return;
    }
    Inject &inj = t->injected[piece];
    inj.data = data;
    inj.retries = 0;
    t->h.add_piece(lt::piece_index_t(piece), std::vector<char>(data.constBegin(), data.constEnd()));
}

void Worker::flushHeld(Torrent &t)
{
    if (t.held.empty())
        return;
    auto held = std::move(t.held);
    t.held.clear();
    for (auto &kv : held)
        inject(t.id, kv.first, kv.second);
}

void Worker::addPeer(const QString &id, const QString &endpoint)
{
    Torrent *t = find(id);
    QString host;
    int port = 0;
    if (!t || !parseHostPort(endpoint, &host, &port, 6881))
        return;
    lt::error_code ec;
    const lt::address a = lt::make_address(host.toStdString(), ec);
    if (ec)
        return;
    const lt::tcp::endpoint ep(a, std::uint16_t(port));
    if (t->removing)
        return;
    if (t->inSession)
        t->h.connect_peer(ep);
    else
        t->pendingPeers.push_back(ep);
}

void Worker::banPeerAddress(const QString &address)
{
    if (!m_ses)
        return;
    lt::error_code ec;
    lt::make_address(address.toStdString(), ec);
    if (ec)
        return;
    m_banned.insert(address);
    applyIpFilter();
}

// libtorrent quirk (2.0.15 and 2.1.3) (read in torrent.cpp / peer_list.cpp, verified by
// tst_bt_inject::unreserveHandsBackToPicker): when a torrent goes from "finished" (only priority-0
// pieces missing) back to "downloading" because priorities changed, the peer list's connect-candidate
// count is only recalculated inside connect_one_peer(), which the session only calls for torrents with
// candidates > 0. Seeds are not candidates while finished, so a torrent whose known peers are all
// seeds never reconnects. Adding one NEW peer entry makes candidates > 0 → connect_one_peer() →
// recalculation → the known seeds become candidates again. We add an RFC 5737 TEST-NET-1 address
// (never routable; the attempt just fails) and also re-announce.
void Worker::wakeTorrent(Torrent &t)
{
    if (!t.inSession)
        return;
    const std::uint32_t n = QRandomGenerator::global()->bounded(1u, 255u);
    const lt::address_v4 dummy(0xC0000200u | n);   // 192.0.2.n
    t.h.connect_peer(lt::tcp::endpoint(dummy, std::uint16_t(QRandomGenerator::global()->bounded(20000, 60000))));
    if (m_online) {
        t.h.force_reannounce(0, -1, lt::torrent_handle::ignore_min_interval);
        if (m_cfg.dht)
            t.h.force_dht_announce();
    }
}

void Worker::refreshSoon(const QString &id)
{
    for (int ms : {300, 1500}) {
        QTimer::singleShot(ms, this, [this, id] {
            Torrent *t = find(id);
            if (!t || !t->inSession || t->removing || t->namesHeld)   // [iss-12] held: every file at 0 on purpose
                return;
            const bool wasLtFinished = t->haveStatus && t->st.is_finished;
            t->st = t->h.status(kStatusFlags);
            t->haveStatus = true;
            if (wasLtFinished && !t->st.is_finished)
                wakeTorrent(*t);
            const std::vector<lt::download_priority_t> ltPrio = t->h.get_file_priorities();
            if (!t->filePrio.empty() && ltPrio != t->filePrio && !t->partPadding) {   // [part-612] the repair gives them
                qCInfo(lcBt) << "file priorities of" << id << "not applied by libtorrent yet; re-applying";
                t->h.prioritize_files(t->filePrio);
                applyFirstLast(*t);   // [dl-1]
                applyReservations(*t);
                applyStreamPriorities(*t);   // [str-1]
            } else if (t->firstLast || t->streamOn) {
                // [dl-1] a file-priority job that landed after the band priorities overwrote them; [str-1] the same
                // for a stream's priorities
                applyFirstLast(*t);
                applyReservations(*t);
                applyStreamPriorities(*t);
            }
            checkFinished(*t);
            const QList<TorrentSnapshot> snaps{makeSnapshot(*t)};
            postFor(*t, [sink = m_sink, snaps] { sink->wSnapshots(snaps); });
        });
    }
}

void Worker::applyIpFilter()
{
    if (!m_ses)
        return;
    lt::ip_filter f;
    lt::error_code ec;
    if (m_cfg.i2pOnly) {   // [i2p-1] I2P peers have no IP address: nobody who has one is a peer here
        f.add_rule(lt::make_address("0.0.0.1"), lt::make_address("255.255.255.255"), lt::ip_filter::blocked);   // an incoming I2P stream has 0.0.0.0
        f.add_rule(lt::make_address("::"), lt::make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"), lt::ip_filter::blocked);
    }
    for (const QString &b : std::as_const(m_banned)) {
        const lt::address a = lt::make_address(b.toStdString(), ec);
        if (!ec)
            f.add_rule(a, a, lt::ip_filter::blocked);
    }
    m_ses->set_ip_filter(f);
}

// ------------------------------------------------------------------------------------------------ alerts
void Worker::scheduleAlerts()
{
    // called on a libtorrent thread
    if (!m_alertsPending.exchange(true))
        QMetaObject::invokeMethod(this, [this] { drainAlerts(); }, Qt::QueuedConnection);
}

void Worker::drainAlerts()
{
    m_alertsPending = false;
    if (!m_ses)
        return;
    std::vector<lt::alert *> alerts;
    m_ses->pop_alerts(&alerts);
    bool dropped = false;
    // [lt-1] the queue was full: a finished piece may be among the lost ones, the next resume data syncs
    // every file (this alert is the last of its batch, so it is looked for first)
    for (const lt::alert *a : alerts)
        if (a->type() == lt::alerts_dropped_alert::alert_type) {
            dropped = true;
            qCWarning(lcBt).noquote() << userText(qs(a->message()));
            for (auto &kv : m_t) {
                Torrent &t = kv.second;
                t.syncAll = true;
                t.syncedInCheck.clear();
                if (!t.ti || librarySeed(t))
                    continue;
                for (int i = 0; i < t.ti->num_pieces(); ++i)   // told again by checkWritten()
                    if (std::size_t(i) >= t.replayed.size() || !t.replayed[std::size_t(i)])
                        t.unwritten.insert(i);
                m_writtenTimer->start(10);
            }
        }
    for (lt::alert *a : alerts) {
        try {
            handleAlert(a);
        } catch (const std::exception &e) {
            qCWarning(lcBt) << "alert handler:" << e.what();
        }
    }
    flushPieceEvents();
    // [readd-617] an alert m_leaving or a readd behind a rename waits for may be among the lost ones (file_renamed_alert
    // is not critical): what libtorrent says now, once this batch is done
    if (dropped)
        watchLeaving(true);
}

// [lt-1] flush_cache() is a job that runs after every write asked for before it; cache_flushed_alert
// follows, in the order of the calls. libtorrent asks for one itself when a torrent is complete (after its
// last piece was verified, so it counts as well)
void Worker::askFlush(Torrent &t)
{
    ++t.flushesAsked;
    t.h.flush_cache();
}

void Worker::fence(Torrent &t)
{
    t.fenced = t.unwritten;
    t.fenceMs = m_clock.elapsed();
    // [iss-5] test seam: the flush is asked that much later (a disk busy with other checks), so the pieces of a
    // seed stay "unwritten" that long
    const int delayMs = qEnvironmentVariableIntValue("MX_BT_TEST_FLUSH_DELAY_MS");
    if (delayMs > 0) {
        t.fenceAt = ++t.flushesAsked;
        QTimer::singleShot(delayMs, this, [this, id = t.id] {
            if (Torrent *x = find(id); x && x->inSession && !x->removing)
                x->h.flush_cache();
        });
        return;
    }
    askFlush(t);
    t.fenceAt = t.flushesAsked;
}

// [part-612] libtorrent 2.1 takes a ticked file's part of a piece out of its part file (part_file::export_file) by reading
// the piece's whole slot there. The last slot ends where its last written block ends: a piece the torrent shares with a
// wanted file, half downloaded when the file is ticked (also after a restart, and in a row that 6.11 left in this error),
// reads short, the priorities are not taken ("file too short"), the torrent stops with that error and every later try
// ends the same way. The part file's last slot is made whole with zeros, never shortened, once the torrent is paused
// (libtorrent's own pause at the error) and its writes are flushed, then the error is cleared and the priorities are
// given again, 3 times at most; then the error stays and says why. The zeros are never taken for data: they are where
// no block was written, libtorrent keeps those blocks as not had, and a piece counts only when its hash fits.
// Test seams: MX_TEST_PART_PAD=off as 6.11 (the error stays), =still the part file is not grown (the tries run out)
QString Worker::partPadText(const Torrent &, const QString &why) const
{
    return MX_TR("The files ticked could not be taken out of the torrent's part file (tried 3 times; Resume tries again): %1")
        .arg(maybeProgramText(why));
}

// [btaway-618] round 8 (engine_engine_partfile errorFromBefore): libtorrent's part_file::export_file makes the ticked file
// and then reads the part file short ("file too short"): the file it made holds nothing yet (zeros, or nothing), and it
// was not on the disk when the wish came (Record::absent), so it is libtorrent's own. Its origin is noted now (noteOrigins
// notes it only once a block of it is counted, which never comes while the error stays): at the next start the file is
// the torrent's and is filled, not taken for somebody else's (zeros are no proof: leftoverIsOwn) with the torrent's file
// downloaded under a free name beside it. A row that 6.11 left in this error has no such note: there the file it made
// keeps its name and the torrent's takes "b (2).bin" (nothing of anyone's is lost). MX_TEST_PART_PAD=off: as 6.11
void Worker::noteExportOrigin(Torrent &t, const lt::file_error_alert &a)
{
    if (a.op != lt::operation_t::partfile_write || a.error != lt::errors::file_too_short || !t.ti || t.rec.absent.isEmpty())
        return;
    if (Q_UNLIKELY(qEnvironmentVariable("MX_TEST_PART_PAD") == QLatin1String("off")))
        return;
    const lt::file_storage &fs = t.ti->layout();
    const std::string save = t.haveStatus && !t.st.save_path.empty() ? t.st.save_path : t.rec.savePath.toStdString();
    const QString named = QDir::cleanPath(QDir::fromNativeSeparators(QString::fromUtf8(a.filename())));
    for (int i : std::as_const(t.rec.absent)) {
        if (t.rec.origins.contains(i))
            continue;
        const QString path = QString::fromStdString(diskPath(fs, t.rec.names, lt::file_index_t(i), save));
        if (QDir::cleanPath(QDir::fromNativeSeparators(path)) != named)
            continue;
        const mx::FileIdentity id = mx::fileIdentityOf(path);
        if (!id.known || !id.proves())
            return;
        t.rec.origins.insert(i, id.toVariant());
        Torrent::OriginWatch &w = t.watch[i];   // its change times from now on, as noteOrigins does
        w.progress = 0;
        w.grewMs = m_clock.elapsed();
        w.settled = false;
        t.begun.insert(i);
        bookOrigins(t);
        t.notesDirty = true;
        persistRecord(t);
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "file" << i << "was made by libtorrent when it was ticked (its part file read short): noted as its own";
        return;
    }
}

bool Worker::partPadAsk(Torrent &t, const lt::file_error_alert &a)
{
    constexpr int kTries = 3;
    if (a.op != lt::operation_t::partfile_write || a.error != lt::errors::file_too_short || !t.ti || !t.inSession)
        return false;
    if (Q_UNLIKELY(qEnvironmentVariable("MX_TEST_PART_PAD") == QLatin1String("off")))
        return false;
    if (t.partPadding && t.partPadFlushAt > 0)   // a try given before the repair (refreshSoon): the repair answers it
        return true;
    if (t.partPadTries >= kTries) {
        qCWarning(lcBt) << "torrent" << t.id.left(8) << "the ticked files still cannot leave the part file after" << kTries
                        << "repairs: the error stays";
        t.partPadding = false;
        return false;
    }
    ++t.partPadTries;
    t.partPadding = true;
    askFlush(t);
    t.partPadFlushAt = t.flushesAsked;
    qCInfo(lcBt) << "torrent" << t.id.left(8) << "libtorrent read its part file short when files were ticked (a piece there"
                 << "only in part): the part file is made whole once its writes are done, try" << t.partPadTries << "of" << kTries;
    return true;
}

void Worker::partPadFlushed(Torrent &t)
{
    t.partPadFlushAt = 0;
    QString why;
    const qint64 added = padPartFile(t, &why);
    if (added < 0) {
        qCWarning(lcBt).noquote() << "torrent" << t.id.left(8) << "its part file cannot be made whole:" << userText(why) << "- the error stays";
        t.partPadding = false;
        t.partPadTries = 3;
        const QString msg = partPadText(t, why);
        postFor(t, [sink = m_sink, id = t.id, msg] { sink->wTorrentError(id, msg); });
        return;
    }
    qCInfo(lcBt) << "torrent" << t.id.left(8) << "part file made whole:" << added << "bytes of zeros at its end (blocks not had);"
                 << "the priorities are given again";
    const bool run = bool(t.h.flags() & lt::torrent_flags::auto_managed);   // a pause of the user unsets it (pauseTorrent)
    t.h.clear_error();
    t.h.prioritize_files(t.filePrio);
    applyFirstLast(t);   // [dl-1] file priorities overwrite piece priorities
    applyReservations(t);
    applyStreamPriorities(t);
    if (run)
        runNow(t, "the repair of its part file");
}

// libtorrent's part file (.<id>.parts in the save folder): the number of pieces and the piece size (big endian), a slot
// number per piece (-1: none), rounded up to 1 KiB, then the slots, a piece size each. Grown to the end of its last slot;
// the bytes added (0: nothing to do), -1 with why
qint64 Worker::padPartFile(const Torrent &t, QString *why) const
{
    const std::string save = t.haveStatus && !t.st.save_path.empty() ? t.st.save_path : t.rec.savePath.toStdString();
    QFile f(QDir(QString::fromStdString(save)).filePath(QLatin1Char('.') + t.id + QStringLiteral(".parts")));
    if (!f.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {   // never made here
        *why = f.errorString();
        return -1;
    }
    const qint64 pieces = t.ti->num_pieces(), size = t.ti->piece_length();
    const qint64 header = ((2 + pieces) * 4 + 1023) & ~qint64(1023);
    const QByteArray h = f.read(header);
    if (h.size() < header || qFromBigEndian<quint32>(h.constData()) != quint32(pieces) || qFromBigEndian<quint32>(h.constData() + 4) != quint32(size)) {
        *why = QStringLiteral("not a part file of this torrent");
        return -1;
    }
    qint64 last = -1;
    for (qint64 i = 0; i < pieces; ++i) {
        const qint32 slot = qFromBigEndian<qint32>(h.constData() + 8 + 4 * i);
        if (slot >= 0 && slot < pieces)
            last = qMax(last, qint64(slot));
    }
    const qint64 now = f.size();
    if (Q_UNLIKELY(qEnvironmentVariable("MX_TEST_PART_PAD") == QLatin1String("still")))
        return 0;
    if (now > header)   // a slot written that the header on the disk does not list yet
        last = qMax(last, (now - header - 1) / size);
    const qint64 whole = header + (last + 1) * size;
    if (last < 0 || now >= whole)
        return 0;
    if (!f.resize(whole)) {   // longer only: nothing of the torrent writes to it now (paused, flushed)
        *why = f.errorString();
        return -1;
    }
    return whole - now;
}

void Worker::onFlushed(Torrent &t)
{
    t.flushesDone = qMin(t.flushesDone + 1, t.flushesAsked);
    if (t.fenceAt == 0 || t.flushesDone < t.fenceAt)
        return;
    t.fenceAt = 0;
    for (const int p : std::exchange(t.fenced, {}))
        if (t.unwritten.erase(p)) {
            notePieces(t).pieceDone << p;
            if (t.streamOn)
                askOnDisk(t, p);
        }
    t.wroteAll = t.unwritten.empty();
    m_writtenTimer->start(0);   // tells of them, and of the finished torrent
}

// [lt-1] a verified piece stays in libtorrent's download queue until its last block is written. A complete
// torrent has no such queue any more although the last pieces may still wait: there a flush tells
void Worker::checkWritten()
{
    if (!m_ses)
        return;
    bool more = false;
    const qint64 now = m_clock.elapsed();
    QStringList ids;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.inSession || t.removing) {
            t.unwritten.clear();
            continue;
        }
        if (!t.unwritten.empty()) {
            std::vector<lt::partial_piece_info> q;
            t.h.get_download_queue(q);
            const lt::torrent_status st = t.h.status(lt::torrent_handle::query_pieces);   // after the queue
            if (st.is_seeding) {
                if (t.fenceAt == 0 || now - t.fenceMs > 10000)
                    fence(t);
                continue;
            }
            std::set<int> waiting;
            for (const lt::partial_piece_info &pp : q)
                waiting.insert(static_cast<int>(pp.piece_index));
            for (auto it = t.unwritten.begin(); it != t.unwritten.end();) {
                const int p = *it;
                if (waiting.count(p)) {
                    ++it;
                    continue;
                }
                it = t.unwritten.erase(it);
                if (p >= int(st.pieces.size()) || !st.pieces[lt::piece_index_t(p)])   // writing it failed
                    continue;
                notePieces(t).pieceDone << p;
                if (t.streamOn)   // [str-1] a player may wait for it: told as soon as the files hold it
                    askOnDisk(t, p);
            }
            more = more || !t.unwritten.empty();
            t.wroteAll = t.unwritten.empty();
        }
        if (std::exchange(t.wroteAll, false))
            ids << kv.first;
    }
    flushPieceEvents();
    for (const QString &id : std::as_const(ids))
        if (Torrent *t = find(id))
            checkFinished(*t);
    if (more && !m_writtenTimer->isActive())
        m_writtenTimer->start(10);
}

// [iss-9] the torrents with piece events waiting: the alerts are drained ten times a second, and going
// through every torrent each time was most of the idle time with thousands of library seeds
Worker::Torrent &Worker::notePieces(Torrent &t)
{
    m_pieceEvents.insert(t.id);
    return t;
}

void Worker::flushPieceEvents()
{
    if (m_pieceEvents.isEmpty())
        return;
    const QSet<QString> ids = std::exchange(m_pieceEvents, {});
    m_pieceFlushSteps += ids.size();
    for (const QString &id : ids) {
        Torrent *found = find(id);
        if (!found)
            continue;
        Torrent &t = *found;
        if (!t.pieceDone.isEmpty() || !t.pieceFail.isEmpty()) {
            const QList<int> done = std::exchange(t.pieceDone, {});
            const QList<int> fail = std::exchange(t.pieceFail, {});
            if (!done.isEmpty())
                bookWritten(t);   // [i77-618] counted before the window sees the pieces (as with a snapshot)
            postFor(t, [sink = m_sink, id = t.id, done, fail] { sink->wPieces(id, done, fail); });
        }
        if (!t.pieceOnDisk.isEmpty()) {   // [str-1] after the finished pieces
            const QList<int> onDisk = std::exchange(t.pieceOnDisk, {});
            postFor(t, [sink = m_sink, id = t.id, onDisk] { sink->wPiecesOnDisk(id, onDisk); });
        }
    }
}

void Worker::onMetadata(Torrent &t)
{
    if (t.metadataReported || !t.inSession)
        return;
    auto ti = t.h.torrent_file();
    if (!ti || !ti->is_valid())
        return;
    t.ti = ti;
    t.metadataReported = true;
    applyAutoTrackers(t);   // [iss-4] now it is known whether the torrent is private
    if (t.rec.takeNothing) {   // [i2p-1] libtorrent has started it without a check of the files: from now on as any other
        t.rec.takeNothing = false;
        persistRecord(t);
    }
    if (!m_cfg.webSeeds)
        for (const std::string &w : t.h.url_seeds())
            t.h.remove_url_seed(w);
    if (t.rec.name.isEmpty()) {
        t.rec.name = qs(ti->name());
        persistRecord(t);
    }
    // [iss-12] the names of its files are not decided: every file stays at priority 0 (holdForNames) until the
    // facade has decided them (wTorrentMetadata(decide) -> decideNames)
    const bool decide = !t.rec.namesDecided && t.rec.seededPath.isEmpty();
    if (decide) {
        t.namesHeld = true;
        writeTorrentFileNow(t);   // no resume data is written while it is held: a stop meanwhile keeps the metadata
        applyStreamPeers();
    } else {
        metadataPriorities(t);
    }
    // [iss-9] a library seed: the facade reads its piece hashes from libtorrent's own torrent_info (one copy)
    const bool lib = librarySeed(t);
    const QByteArray hashes = lib ? QByteArray() : v1PieceHashes(*ti);
    const std::shared_ptr<const lt::torrent_info> shared = lib ? ti : nullptr;
    const TorrentSnapshot snap = makeSnapshot(t);
    const bool engine = decide && t.rec.engineNames;   // [ask-612]
    postFor(t, [sink = m_sink, id = t.id, hashes, snap, shared, decide, engine] { sink->wTorrentMetadata(id, hashes, snap, shared, decide, engine); });
}

void Worker::metadataPriorities(Torrent &t, const std::vector<lt::download_priority_t> *given)
{
    t.filePrio = given ? *given : t.h.get_file_priorities();
    if (!t.pendingWanted.isEmpty()) {
        applyWanted(t, t.pendingWanted);
        t.pendingWanted.clear();
    }
    applyFirstLast(t);   // [dl-1] the band pieces are known now
    applyReservations(t);
    if (inStreamCache(t.rec.savePath) && !t.streamOn && t.ti) {   // [str-1] nothing until the engine names the pieces players read
        t.streamOn = t.streamRestrict = true;
        t.h.prioritize_pieces(std::vector<lt::download_priority_t>(std::size_t(t.ti->num_pieces()), lt::dont_download));
        applyStreamPeers();
    }
}

bool Worker::reallyFinished(const Torrent &t) const
{
    // [iss-12] held: nothing is wanted yet, it is not done; also when libtorrent's status has the metadata before the
    // metadata alert (onMetadata) is handled: its files are at 0 then too
    if (!t.haveStatus || !t.st.has_metadata || t.namesHeld || (!t.rec.namesDecided && t.rec.seededPath.isEmpty()))
        return false;
    if (!(t.st.is_finished || t.st.is_seeding))
        return false;
    if (isChecking(t.st.state) || !t.unwritten.empty())
        return false;
    // [net-611] a cut move: not before the full check of its files where it was moved to (while it is still to be moved
    // it is where it was, checked there)
    if (t.rec.fullCheck && t.rec.movingTo.isEmpty())
        return false;
    // libtorrent's is_finished can be stale right after a priority change (file priorities reach the
    // picker only after a disk job): the files themselves are the ground truth
    if (t.inSession && t.ti && !t.st.is_seeding) {
        std::vector<std::int64_t> fp;
        t.h.file_progress(fp, lt::torrent_handle::piece_granularity);
        const lt::file_storage &fs = t.ti->layout();
        for (int i = 0; i < fs.num_files() && std::size_t(i) < fp.size(); ++i) {
            const lt::file_index_t fi(i);
            const bool wanted = !fs.pad_file_at(fi)
                                && (std::size_t(i) >= t.filePrio.size() || t.filePrio[std::size_t(i)] != lt::dont_download);
            if (wanted && fp[std::size_t(i)] < fs.file_size(fi))
                return false;
        }
    }
    for (int p : t.reserved) {
        if (naturalPiecePriority(t, p) == lt::dont_download)
            continue;
        const bool have = int(t.st.pieces.size()) > p ? t.st.pieces[lt::piece_index_t(p)] : false;
        if (!have)
            return false;
    }
    return true;
}

void Worker::checkFinished(Torrent &t)
{
    const bool fin = reallyFinished(t);
    if (fin && !t.rec.complete && !t.rec.noRow && t.rec.seededPath.isEmpty()) {   // [btaway-618] round 6
        t.rec.complete = t.rec.completeKnown = true;
        persistRecord(t);
    }
    if (fin && !t.finishedReported) {
        t.finishedReported = true;
        postFor(t, [sink = m_sink, snap = makeSnapshot(t)] { sink->wTorrentFinished(snap); });
        requestResume(t);
        if (!m_cfg.seedCompleted && t.rec.seededPath.isEmpty())   // [seed-611] its "completed" is on its way now
            pauseTellingTrackers(t, [this](const Torrent &x) { return !m_cfg.seedCompleted && reallyFinished(x); }, Torrent::Stopped::SeedingOff);
    } else if (!fin && t.finishedReported && t.haveStatus && !(t.st.is_finished || t.st.is_seeding)) {
        t.finishedReported = false;   // more pieces wanted again (wanted files / recheck)
    }
}

void Worker::handleAlert(lt::alert *a)
{
    if (!m_probes.empty() && probeAlert(a))   // [parent-files]
        return;
    if (!m_swapStopping.empty())   // [drop-612] a tracker's answer to the stop of a torrent paused for a drop
        swapStopAlert(a);
    switch (a->type()) {
    case lt::add_torrent_alert::alert_type: {
        auto *aa = static_cast<lt::add_torrent_alert *>(a);
        const QString id = hexId(aa->params.ti ? aa->params.ti->info_hashes() : aa->params.info_hashes);
        if (m_libInFlight.remove(id) && m_libInFlight.isEmpty())   // [iss-9] the batch is in: the next one
            libraryBatchLanded();
        // [readd-617] the add of an earlier one of the id, removed (and the id added again) before libtorrent had it
        if (Torrent *f = leavingFront(id); f && !f->inSession && !f->later) {
            if (aa->error) {
                const QString msg = qs(aa->error.message());
                qCInfo(lcBt) << "torrent" << id.left(8) << "an earlier add of it failed:" << msg;
                leavingGone(id);
                break;
            }
            f->h = aa->handle;
            f->inSession = true;
            if (f->quiet)
                f->h.replace_trackers({});
            const lt::remove_flags_t how = removeHow(*f);
            f->deleting = bool(how);
            testKeep(f->h);
            m_ses->remove_torrent(f->h, how);
            break;
        }
        Torrent *t = find(id);
        if (aa->error) {
            const QString msg = qs(aa->error.message());
            qCWarning(lcBt) << "add failed" << id << msg;
            const quint64 gen = t ? t->gen : 0;   // [readd-617]
            if (t && !t->inSession) {
                deletePersisted(id);
                m_t.erase(id);
                bookDrop(id);   // [i77-618]
            }
            post([sink = m_sink, id, msg, gen] {
                if (!sink->wCurrent(id, gen))
                    return;
                sink->wTorrentError(id, msg);
                sink->wTorrentRemoved(id, gen);
            });
            break;
        }
        if (!t) {   // unknown (should not happen) → drop it
            m_ses->remove_torrent(aa->handle);
            break;
        }
        t->h = aa->handle;
        t->inSession = true;
        m_byHandle[aa->handle] = id;
        if (t->removing) {
            if (t->quiet)
                t->h.replace_trackers({});
            const lt::remove_flags_t how = removeHow(*t);
            t->deleting = bool(how);   // [readd-617]
            testKeep(t->h);
            m_ses->remove_torrent(t->h, how);
            break;
        }
        if (t->rec.i2p == 1)   // [i2p-1] "also": the .torrent or the resume data may have set it
            t->h.unset_flags(lt::torrent_flags::i2p_torrent);
        if (t->leavingOnly)   // [readd-617] r5 (F4): made so while its add was on its way
            quietToLeave(*t, nullptr);
        // [bt-2] a shared file offered as a torrent is not announced on the LAN (Local Service Discovery): libtorrent
        // announces the running torrents in turn, all of them every 5 minutes, one packet each, so 5,000 shared
        // files sent 17 multicast packets a second to every machine of the LAN (measured), for info hashes nobody
        // there knows. A LAN peer that downloads one still finds this seed: its own announce reaches the session,
        // which connects to it whatever this flag says (librarySeedsQuietOnTheLan). Also a seed added before 6.01,
        // whose resume data has no such flag
        // [iss-47] round 3: nor by libtorrent on the DHT: it announced every torrent once in 15 minutes, 1,200 library
        // seeds one every 0.75 s, and its own packets spent the DHT's send budget, so the queries of other nodes went
        // without an answer (measured: none of 617 in a minute, tst_bt_dht) and the user's own torrents waited behind
        // them. They take turns at a bounded rate instead (libDhtTick)
        if (quietSeed(*t)) {   // [seed-611] also a torrent without its row; a private one is never announced by us
            t->h.set_flags(lt::torrent_flags::disable_lsd | lt::torrent_flags::disable_dht);
            if (!(t->ti && t->ti->priv()) && !t->leavingOnly)   // [readd-617] r5: not one that only leaves
                libDhtJoin(*t);
        }
        t->st = t->h.status(kStatusFlags);
        t->haveStatus = true;
        if (t->rec.priority > 0)
            t->h.queue_position_top();
        else if (t->rec.priority < 0)
            t->h.queue_position_bottom();
        const bool swapBack = t->swap.step == Torrent::Swap::Adding;   // [frag-611] the same torrent back at once: no new add
        if (swapBack) {
            if (auto ti = t->h.torrent_file(); ti && ti->is_valid())
                t->ti = ti;
        } else {
            const TorrentSnapshot snap = makeSnapshot(*t);
            postFor(*t, [sink = m_sink, snap, seeded = t->rec.seededPath] { sink->wTorrentAdded(snap, seeded); });
            // [iss-12] its files got free names: the engine follows. [readd-617] r4: also the names it took (rebaseNames)
            // r5 (F5): Record::namesUntold stays until the engine has taken them: r6, its row confirms the names it follows
            // (namesTaken; the snapshot says namesUntold, every snapshot of the torrent asks again until then). A stop
            // before that tells them again from here at the next start (a restored add comes this way too; the same names
            // again are no change)
            if (const QString told = m_namesText.take(t->id); !told.isEmpty() || t->rec.namesUntold) {
                postFor(*t, [sink = m_sink, id = t->id, told, snap] { sink->wRenamed(id, true, told, snap); });
                if (t->rec.namesUntold)
                    crashSeam(7);   // posted, not yet taken (the record still says untold)
            }
        }
        if (t->st.has_metadata)
            onMetadata(*t);
        {
            auto ops = std::move(t->pendingOps);
            t->pendingOps.clear();
            const QString tid = t->id;
            for (auto &op : ops)
                op();
            t = find(tid);
            if (!t)
                break;
        }
        if (m_trackersAsked.remove(t->id))   // [rare-604]
            requestTrackers(t->id);
        for (const lt::tcp::endpoint &ep : t->pendingPeers)
            t->h.connect_peer(ep);
        t->pendingPeers.clear();
        if (!isChecking(t->st.state))
            flushHeld(*t);
        if (swapBack)   // [frag-611]
            swapAdded(*t);
        else if (!t->rec.drop.isEmpty() && t->swap.step == Torrent::Swap::None && t->ti)   // [frag-611] a drop a stop cut
            swapRecover(*t);
        if (!librarySeed(*t))
            requestResume(*t);
        break;
    }
    case lt::metadata_received_alert::alert_type: {
        auto *ma = static_cast<lt::metadata_received_alert *>(a);
        if (Torrent *t = find(ma->handle)) {
            // [find-612] test seam of tst_engine_names: MX_TEST_METADATA_LATE=<ms> holds the worker that long before it takes
            // the metadata (a loaded computer); libtorrent goes on meanwhile, the torrent finished in it
            if (const int late = Q_LIKELY(!qEnvironmentVariableIsSet("MX_TEST_METADATA_LATE")) ? 0 : qEnvironmentVariableIntValue("MX_TEST_METADATA_LATE"); late > 0) {
                qCInfo(lcBt) << "MX_TEST_METADATA_LATE: the worker takes the metadata" << int(late) << "ms late";
                QThread::msleep(static_cast<unsigned long>(late));
            }
            t->st = t->h.status(kStatusFlags);
            onMetadata(*t);
            requestResume(*t);
        }
        break;
    }
    case lt::state_update_alert::alert_type: {
        auto *su = static_cast<lt::state_update_alert *>(a);
        ++m_testStateUpdates;   // [readd-617] stateUpdateNowForTests
        QList<TorrentSnapshot> snaps;
        QList<quint64> gens;   // [readd-617]
        QList<TransferInfo> upChanged;
        QSet<QString> refreshed, seenUp;
        const qint64 now = m_clock.elapsed();
        guardJudge();   // [ghost-618] the torrents no settled tell names, or no word for 30 s
        for (const lt::torrent_status &s : su->status) {
            Torrent *t = find(s.handle);
            if (!t || t->removing)
                continue;
            const bool wasChecking = t->haveStatus && isChecking(t->st.state);
            const bool wasLtFinished = t->haveStatus && t->st.is_finished;
            if (t->haveStatus && s.all_time_upload > t->st.all_time_upload) {   // [iss-47] it sent file data
                t->rec.trace.lastUploadMs = QDateTime::currentMSecsSinceEpoch();
                noteTrace(*t);
            }
            t->st = s;
            // [btaway-618] round 6: held upload-only: so it stays (whatever gave it back its downloads)
            if (t->uploadHold && (!(s.flags & lt::torrent_flags::upload_mode) || (s.flags & lt::torrent_flags::auto_managed))) {
                qCInfo(lcBt) << "torrent" << t->id.left(8) << "is held upload-only again (its flags were changed)";
                t->h.unset_flags(lt::torrent_flags::auto_managed);
                t->h.set_flags(lt::torrent_flags::upload_mode);
            }
            // [ghost-618] a torrent without its row is upload only from its add on: an add on another path (a drop's, a
            // rename's) that came without it gets it back here, and it is said
            if (t->rec.noRow && !(s.flags & lt::torrent_flags::upload_mode) && !t->leavingOnly) {
                t->h.set_flags(lt::torrent_flags::upload_mode);
                qCWarning(lcBt) << "torrent" << t->id.left(8) << "without its row was not upload only: it is again";
            }
            guardWatch(*t, s);   // [ghost-618] its payload counter rose while it may not fetch: held, said
            if (wasLtFinished && !s.is_finished && !isChecking(s.state) && !(s.flags & lt::torrent_flags::paused) && !t->uploadHold)
                wakeTorrent(*t);   // left "finished" (priorities changed): see wakeTorrent()
            t->haveStatus = true;
            if (s.has_metadata && !t->metadataReported)
                onMetadata(*t);
            if (wasChecking && !isChecking(s.state))
                flushHeld(*t);
            refreshPeers(*t, now, upChanged, seenUp);
            refreshQueue(*t);   // [ui-i]
            refreshed.insert(t->id);
            checkFinished(*t);
            snaps.append(makeSnapshot(*t));   // ([i77-618] and what fileOrigins answers: bookWritten)
            gens.append(t->gen);
        }
        sweepUploads(now, refreshed, seenUp, upChanged);
        if (!snaps.isEmpty())
            postSnapshots(snaps, gens);
        postDiag();   // [diag-1]
        break;
    }
    case lt::state_changed_alert::alert_type: {   // [iss-5] a check starts (also the one libtorrent does by itself)
        auto *sa = static_cast<lt::state_changed_alert *>(a);
        if (Torrent *t = find(sa->handle)) {
            if (isChecking(sa->state)) {
                if (!isChecking(sa->prev_state) && !t->checkRunning && !t->inCheck) {
                    t->syncedInCheck.clear();   // [eng-1] a check of its own starts
                    t->inCheck = true;
                }
                t->checkRunning = true;
            }
            else if (isChecking(sa->prev_state))   // out of a check (also one that did not end with torrent_checked)
                t->checkRunning = false;
            if (t->partsWait && !isChecking(sa->state) && !t->removing && t->naming == 0) {   // [mine-612] see namesApplied
                namesApplied(*t);
                break;
            }
            // [iss-12] out of the finished state it was in while its names were decided: see namesApplied
            if (t->recountAfterNames && sa->state == lt::torrent_status::downloading) {
                t->recountAfterNames = false;
                recountPeers();
                // [ask-612] libtorrent's sequential cursor is left past the end while every piece was filtered (held
                // for its names) and an unfiltered piece does not move it back: sequential picking would never start.
                // Its range is set again now that the priorities are in the picker
                if (t->seqOrder && t->ti && t->ti->is_valid())
                    t->h.set_sequential_range(lt::piece_index_t(0), t->ti->last_piece());
            }
            if (t->leaveWaitAtDownloading && sa->state == lt::torrent_status::downloading) {   // [frag-611]
                t->leaveWaitAtDownloading = false;
                namesWaitEnds(*t, true);
                applyStreamPeers();
            }
        }
        break;
    }
    case lt::piece_finished_alert::alert_type: {
        auto *pa = static_cast<lt::piece_finished_alert *>(a);
        if (Torrent *t = find(pa->handle)) {
            const int p = static_cast<int>(pa->piece_index);
            if (std::size_t(p) < t->replayed.size() && t->replayed[std::size_t(p)]) {
                t->replayed[std::size_t(p)] = false;
                break;
            }
            // [frag-611] a piece written back from the sidecar of a drop: the snapshot showed it all along (swapMask), so
            // it is told to nobody again; it is synced with the next resume data that claims it
            if (t->swap.step == Torrent::Swap::Readding && t->swap.pendingReadd.count(p)) {
                t->unsynced.insert(p);
                if (int(t->st.pieces.size()) > p)
                    t->st.pieces.set_bit(pa->piece_index);
                t->resumeDirty = true;
                swapPieceDone(*t, p, true);
                break;
            }
            if (durable::powerCutTest())   // [safe-1] test seam
                if (const auto ti = t->h.torrent_file())
                    notePieceWritten(*ti, t->rec.names, t->haveStatus && !t->st.save_path.empty() ? t->st.save_path : t->rec.savePath.toStdString(),
                                     pa->piece_index);
            if (t->checkRunning) {
                // [iss-5] a check (recheck, or the one without resume data) posts piece_finished for every piece it
                // finds: read from the files, so already on disk. Taken for a downloaded piece waiting to be
                // written, it was left out of the piece map until a flush came back, while the check was already
                // reported done: Verify File called those intact pieces damaged (several checks at once: the disk
                // is busy, the flush late)
                notePieces(*t).pieceDone << p;
            } else {
                t->unsynced.insert(p);   // [lt-1]
                t->unwritten.insert(p);  // [lt-1] checkWritten() tells of it
                if (!m_writtenTimer->isActive())
                    m_writtenTimer->start(10);
            }
            t->injected.erase(p);
            if (int(t->st.pieces.size()) > p)
                t->st.pieces.set_bit(pa->piece_index);
            if (t->reserved.erase(p)) {
                // verified reserved piece: give it its normal priority back so it counts as wanted
                t->h.prioritize_pieces(std::vector<std::pair<lt::piece_index_t, lt::download_priority_t>>{
                    {pa->piece_index, naturalPiecePriority(*t, p)}});
                if (t->reserved.empty())
                    applyStreamPeers();   // [rare-604]
            }
            t->resumeDirty = true;
        }
        break;
    }
    case lt::read_piece_alert::alert_type: {   // [str-1] a verified piece, to compare with the files
        auto *ra = static_cast<lt::read_piece_alert *>(a);
        Torrent *t = find(ra->handle);
        if (!t)
            break;
        const int p = static_cast<int>(ra->piece);
        if (t->swap.step == Torrent::Swap::Reading && t->swap.reading > 0 && t->swap.edges.count(p)) {   // [frag-611]
            swapPieceRead(*t, *ra);
            break;
        }
        if (t->drop.step == Torrent::Drop::Reading && t->drop.edges.count(p)) {   // [after-files] a shared piece of a file that goes
            if (ra->error || ra->size != t->ti->piece_size(ra->piece)) {
                qCWarning(lcBt).noquote() << "torrent" << t->id.left(8) << "piece" << p << "could not be read: its unwanted files stay"
                                          << QString::fromStdString(ra->error.message());
                t->drop = {};
            } else {
                t->drop.edges[p].assign(ra->buffer.get(), ra->buffer.get() + ra->size);
                if (t->ti->v1()) {   // [after2] the bytes are what the torrent verified, or they prove nothing
                    lt::hasher h(ra->buffer.get(), ra->size);
                    if (h.final() == t->ti->hash_for_piece(ra->piece)) t->drop.verified.insert(p);
                }
                bool all = true;
                for (const auto &e : t->drop.edges)
                    all = all && !e.second.empty();
                if (all) {
                    t->drop.step = Torrent::Drop::Flushing;
                    flushAndSettle(*t);   // [flush-1] [frag-611]
                    t->drop.flushAt = t->flushesAsked;
                }
            }
        }
        auto it = t->onDiskAsk.find(p);
        if (it == t->onDiskAsk.end())
            break;
        if (!ra->error && it->second.tries >= onDiskTestMisses() && pieceIsInFiles(*t, p, ra->buffer.get(), ra->size)) {
            if (it->second.tries > 0 && (++t->onDiskLate == 1 || t->onDiskLate % 200 == 0))
                qCInfo(lcBt).noquote() << QStringLiteral("torrent %1 piece %2 was verified before its file held it (%3 more looks); "
                                                         "%4 such pieces so far").arg(t->id.left(8), QString::number(p), QString::number(it->second.tries), QString::number(t->onDiskLate));
            t->onDiskAsk.erase(it);
            notePieces(*t).pieceOnDisk << p;
            break;
        }
        if (++it->second.tries > kOnDiskTries) {
            qCWarning(lcBt).noquote() << "torrent" << t->id.left(8) << "piece" << p << "is verified but its file does not hold it"
                                      << (ra->error ? QString::fromStdString(ra->error.message()) : QString());
            t->onDiskAsk.erase(it);
            break;
        }
        const QString id = t->id;
        // [timers-615] one per piece: coarse
        QTimer::singleShot(onDiskRetryMs(it->second.tries), Qt::CoarseTimer, this, [this, id, p] { readForOnDisk(id, p); });
        break;
    }
    case lt::hash_failed_alert::alert_type: {
        auto *ha = static_cast<lt::hash_failed_alert *>(a);
        if (Torrent *t = find(ha->handle)) {
            const int p = static_cast<int>(ha->piece_index);
            if (t->swap.step == Torrent::Swap::Readding && t->swap.pendingReadd.count(p)) {   // [frag-611]
                swapPieceDone(*t, p, false);
                break;
            }
            if (t->ti && !t->rec.absent.isEmpty()) {   // [frag-611] its blocks were written: the files are begun (noteOrigins)
                const lt::file_storage &fs = t->ti->layout();
                for (const lt::file_slice &sl : fs.map_block(ha->piece_index, 0, fs.piece_size(ha->piece_index)))
                    if (sl.size > 0 && t->rec.absent.contains(static_cast<int>(sl.file_index))) {
                        const int fi = static_cast<int>(sl.file_index);
                        t->begun.insert(fi);
                        // the failed piece takes its blocks out of the progress, but libtorrent wrote them (some may
                        // still be on their way to the file): taken as growth, the file settles again after a flush
                        auto w = t->watch.find(fi);
                        if (w != t->watch.end()) {
                            w->second.grewMs = m_clock.elapsed();
                            if (std::exchange(w->second.settled, false) && t->rec.origins.contains(fi)) {
                                QVariantMap m = t->rec.origins.value(fi);
                                m.insert(QStringLiteral("still"), QStringLiteral("0"));
                                m.remove(QStringLiteral("prog"));
                                t->rec.origins.insert(fi, m);
                                t->notesDirty = true;
                            }
                        }
                        lookOrigin(*t, fi, Look::Libtorrent);
                    }
            }
            auto it = t->injected.find(p);
            if (it != t->injected.end() && it->second.retries < 2) {
                // our data was pre-verified: a peer's bad block was mixed in. libtorrent resets the
                // piece asynchronously (disk clear): re-inject a little later.
                ++it->second.retries;
                const QString id = t->id;
                QTimer::singleShot(400, Qt::CoarseTimer, this, [this, id, p] {   // [timers-615] per piece
                    Torrent *tt = find(id);
                    if (!tt || !tt->inSession)
                        return;
                    auto i2 = tt->injected.find(p);
                    if (i2 == tt->injected.end())
                        return;
                    tt->h.add_piece(lt::piece_index_t(p), std::vector<char>(i2->second.data.constBegin(), i2->second.data.constEnd()));
                });
            } else {
                if (it != t->injected.end())
                    t->injected.erase(it);
                notePieces(*t).pieceFail << p;
            }
        }
        break;
    }
    case lt::torrent_finished_alert::alert_type: {
        auto *fa = static_cast<lt::torrent_finished_alert *>(a);
        if (Torrent *t = find(fa->handle)) {
            t->st = t->h.status(kStatusFlags);
            t->haveStatus = true;
            t->sharingChecked = false;   // [net-611] G4 complete now: looked at again (the next tick)
            t->wantsMore = false;        // [mine-614]
            changedKeptFound(*t);        // [btaway-618] round 8d: repaired after a check that may repair
            checkFinished(*t);
            requestResume(*t);
        }
        break;
    }
    case lt::torrent_checked_alert::alert_type: {
        auto *ca = static_cast<lt::torrent_checked_alert *>(a);
        if (Torrent *t = find(ca->handle)) {
            const bool asked = t->checksDone < t->checksAsked;   // a recheck(), not the check at the add
            // [lt-1] the check found pieces no alert told of. [eng-1] Not the check at the add of resume data
            // libtorrent accepted: it claims only pieces that were synced (resumeTrusted)
            if (asked || !t->resumeTrusted)
                t->syncAll = true;
            t->resumeTrusted = false;   // a later check is a recheck
            t->inCheck = false;         // [eng-1] the next save with syncAll ends the files' once-per-check list
            t->checkRunning = false;   // [iss-5]
            if (asked) ++t->checksDone;   // [ver-1] a recheck() ended (not the check when it was added)
            if (t->fullCheckRunning) {   // [net-611] the full check where a cut move put it: it may count as finished now
                t->fullCheckRunning = false;
                if (t->rec.fullCheck && t->rec.movingTo.isEmpty()) {
                    t->rec.fullCheck = false;
                    persistRecord(*t);
                    if (std::exchange(t->fullCheckDrive, false))   // [btaway-618]
                        qCInfo(lcBt) << "torrent" << t->id.left(8) << "was checked in full (its resume data was not taken on trust)";
                    else
                        qCInfo(lcBt) << "torrent" << t->id.left(8) << "was checked in full where it was moved to";
                }
            }
            changedKeptFound(*t);    // [btaway-618] round 8d (before the hold looks at it)
            uploadHoldChecked(*t);   // [btaway-618] round 6
            if (t->recheckOfFinished) {
                t->recheckOfFinished = false;
                // the libtorrent quirk of wakeTorrent(): a finished torrent that lost pieces in the
                // check would never connect to the seeds it knows again
                if (!t->h.status({}).is_finished && !t->uploadHold) wakeTorrent(*t);   // [btaway-618] round 6: not while held
            }
            if (t->swap.step == Torrent::Swap::Checking)   // [frag-611] the check of the safe way is over: the pieces back
                swapChecked(*t);
            else if (t->swap.step == Torrent::Swap::Settling)   // [frag-611] back with the edited resume data
                swapSettled(*t);
            if (t->drop.step == Torrent::Drop::Checking) {   // [after-files] the shared pieces written again
                const lt::torrent_status now = t->h.status(lt::torrent_handle::query_pieces);
                int put = 0, wrong = 0;
                for (auto &e : t->drop.edges) {
                    const lt::piece_index_t pi(e.first);
                    if (!t->drop.readd.count(e.first) || e.second.empty() || (e.first < int(now.pieces.size()) && now.pieces[pi]))
                        continue;
                    if (t->ti->v1() && !t->drop.verified.count(e.first)) {   // [after2] not the torrent's data: fetched again
                        ++wrong;
                        continue;
                    }
                    t->h.add_piece(pi, std::move(e.second));
                    ++put;
                    putOwnWrites(*t, e.first);   // [stay-612]
                }
                qCInfo(lcBt).noquote() << "torrent" << t->id.left(8) << "checked after its unwanted files went:" << put
                                       << "shared pieces written again," << wrong << "read with other data (fetched again)";
                t->drop = {};
                if (const int ms = qEnvironmentVariableIntValue("MX_TEST_DROP_LOOK_AFTER_PUT"); Q_UNLIKELY(ms > 0 && put > 0)) {
                    // [stay-612] test seam: the rule's look right after the write back, as a look that came after it and
                    // saw no change of the count (the check took the piece and the write back gave it again in between)
                    const QString id = t->id;
                    QTimer::singleShot(ms, this, [this, id] {
                        Torrent *tt = find(id);
                        if (!tt) return;
                        qCWarning(lcBt) << "MX_TEST_DROP_LOOK_AFTER_PUT: the rule looks at the files with an origin";
                        for (int f : tt->rec.origins.keys())
                            lookOrigin(*tt, f, Look::Rule);
                    });
                }
            }
            if (t->pauseAfterCheck) {
                t->pauseAfterCheck = false;
                t->h.unset_flags(lt::torrent_flags::auto_managed);
                t->h.pause();
                t->resumeDirty = true;
            }
            // [crashlie-618] r2m: the check asked with RecheckNothingFetched ended: every wanted piece found, it uploads as before
            // (also auto-managed again); else it stays upload only until its row's resume (resumeTorrent). [btaway-618] round
            // 8c: that is uploadHoldChecked above (the hold of a finished torrent)
            if (std::exchange(t->recheckAfterCheck, false)) {   // [crashlie-618] r2: asked while the resume data was checked
                const QString id = t->id;
                const unsigned how = std::exchange(t->recheckAfterHow, 0u);   // r2m
                QTimer::singleShot(0, this, [this, id, how] { recheck(id, how); });
            }
            t->st = t->h.status(kStatusFlags);
            // [lt-1] a library file that changed since it was hashed: the torrent is not a seed any more and
            // would be completed from other people, over the user's file. It goes, the library seeds the
            // file as it is now
            if (librarySeed(*t) && !t->removing && !t->st.is_seeding && !t->st.is_finished && !isChecking(t->st.state)) {
                qCInfo(lcBt) << "not seeding" << userText(t->rec.seededPath) << "any more: the file changed";
                removeTorrent(t->id, false);
                break;
            }
            // [dl-1] the check re-derives piece priorities from the file priorities: band pieces again
            if (t->firstLast) {
                applyFirstLast(*t);
                applyReservations(*t);
            }
            flushHeld(*t);
        }
        break;
    }
    case lt::torrent_paused_alert::alert_type:
    case lt::torrent_resumed_alert::alert_type: {
        auto *ta = static_cast<lt::torrent_alert *>(a);
        if (Torrent *t = find(ta->handle)) {
            if (t->resumeDirty)
                requestResume(*t);
            // [iss-12] paused for a rename: its files are let go now, they move
            if (a->type() == lt::torrent_paused_alert::alert_type && t->renaming && t->renaming->waitingPause) {
                t->renaming->waitingPause = false;
                renameNext(*t);
            }
        }
        break;
    }
    case lt::save_resume_data_alert::alert_type: {
        auto *ra = static_cast<lt::save_resume_data_alert *>(a);
        // [readd-617] by info hash: the answer to an earlier add of the id (removed, the id added again) is not written over
        // the record of the new one
        const QString rid = hexId(ra->params.ti ? ra->params.ti->info_hashes() : ra->params.info_hashes);
        if (const Torrent *cur = find(rid); !cur || (cur->inSession && cur->h == ra->handle))
            writeResume(ra->params);
        if (Torrent *t = find(ra->handle)) {   // [frag-611] the answer to the drop's own ask: edited
            ++t->resumeGot;
            if (t->swap.step == Torrent::Swap::Saving && t->resumeGot >= t->swap.saveAt)
                swapResume(*t, ra->params);
            if (t->swapOpsAt > 0 && t->resumeGot >= t->swapOpsAt) {   // [frag-611] D4: after the drop's last save
                t->swapOpsAt = 0;
                swapRunOps(*t);
            }
        }
        if (m_resumePending > 0)
            --m_resumePending;
        if (m_resumePending == 0)
            m_quitSaving = false;
        break;
    }
    case lt::save_resume_data_failed_alert::alert_type: {
        auto *ra = static_cast<lt::save_resume_data_failed_alert *>(a);
        if (Torrent *t = find(ra->handle)) {   // [frag-611]
            ++t->resumeGot;
            if (t->swap.step == Torrent::Swap::Saving && t->resumeGot >= t->swap.saveAt)
                swapResumeFailed(*t);
            if (t->swapOpsAt > 0 && t->resumeGot >= t->swapOpsAt) {   // [frag-611] D4: after the drop's last save
                t->swapOpsAt = 0;
                swapRunOps(*t);
            }
        }
        if (m_resumePending > 0)
            --m_resumePending;
        if (m_resumePending == 0)
            m_quitSaving = false;
        if (ra->error != lt::errors::resume_data_not_modified)
            qCInfo(lcBt) << "save_resume_data failed:" << qs(ra->error.message());
        break;
    }
    case lt::torrent_removed_alert::alert_type: {
        auto *ra = static_cast<lt::torrent_removed_alert *>(a);
        const QString id = hexId(ra->info_hashes);
        if (leavingFront(id) && testSwallow("removed"))
            break;
        if (testHold("removed", id, ra->handle))
            break;
        onRemovedAlert(id, ra->handle);
        break;
    }
    case lt::torrent_delete_failed_alert::alert_type:
    case lt::torrent_deleted_alert::alert_type: {
        // [readd-617] the files of a removed torrent are deleted (or not): a new add of the id may go to libtorrent now
        const bool failed = a->type() == lt::torrent_delete_failed_alert::alert_type;
        const auto *da = failed ? static_cast<lt::torrent_delete_failed_alert *>(a) : nullptr;
        if (da && da->error)   // libtorrent also posts this (with no error) for torrents without metadata
            qCWarning(lcBt) << "deleting files failed:" << qs(da->error.message());
        const QString id = hexId(da ? da->info_hashes : static_cast<lt::torrent_deleted_alert *>(a)->info_hashes);
        const lt::torrent_handle dh = static_cast<lt::torrent_alert *>(a)->handle;
        if ((leavingFront(id) || find(id)) && testSwallow("deleted"))
            break;
        if (testHold("deleted", id, dh))
            break;
        onDeletedAlert(id, dh);
        break;
    }
    case lt::torrent_error_alert::alert_type: {
        auto *ea = static_cast<lt::torrent_error_alert *>(a);
        if (Torrent *t = find(ea->handle); t && !t->partPadding) {   // [part-612] not while it is repaired
            const QString msg = qs(ea->error.message()) + (ea->filename() && *ea->filename() ? QStringLiteral(" (%1)").arg(QString::fromUtf8(ea->filename())) : QString());
            postFor(*t, [sink = m_sink, id = t->id, msg] { sink->wTorrentError(id, msg); });
            t->resumeDirty = true;
        }
        break;
    }
    case lt::file_prio_alert::alert_type: {   // [part-612] the priorities are taken: a repair is over
        if (Torrent *t = find(static_cast<lt::file_prio_alert *>(a)->handle); t && t->partPadFlushAt == 0) {
            if (std::exchange(t->partPadding, false))
                qCInfo(lcBt) << "torrent" << t->id.left(8) << "the ticked files left the part file after its repair";
            t->partPadTries = 0;
        }
        break;
    }
    case lt::cache_flushed_alert::alert_type: {   // [safe-1]
        if (Torrent *t = find(static_cast<lt::cache_flushed_alert *>(a)->handle)) {
            onFlushed(*t);   // [lt-1]
            if (t->partPadding && t->partPadFlushAt > 0 && t->flushesDone >= t->partPadFlushAt)   // [part-612]
                partPadFlushed(*t);
            // [after-files] [flush-1] the files are deleted only after the drop's own flush, not an earlier one
            if (t->settleFlushAt > 0 && t->flushesDone >= t->settleFlushAt)   // [frag-611] the look at files that stood still (before a drop's looks)
                settleOrigins(*t);
            if (t->drop.step == Torrent::Drop::Flushing && t->ti && t->flushesDone >= t->drop.flushAt)
                dropReleased(*t);
            if (t->swap.step == Torrent::Swap::Flushing && t->ti && t->flushesDone >= t->swap.flushAt)   // [frag-611]
                swapFlushed(*t);
            else if (t->swap.step == Torrent::Swap::Readding && t->swap.endFlush && t->flushesDone >= t->swap.flushAt)
                swapEnd(*t, QStringLiteral("written back"));
            if (std::exchange(t->saveAfterFlush, false)) {
                if (m_resumePending > 0)
                    --m_resumePending;
                requestResume(*t);
                if (m_resumePending == 0)
                    m_quitSaving = false;
            }
            if (t->engineFlushAt > 0 && t->flushesDone >= t->engineFlushAt) {   // [flush-1] the answer to the engine's ask
                t->engineFlushAt = 0;
                postFor(*t, [sink = m_sink, id = t->id] { sink->wFlushed(id); });
            }
        }
        break;
    }
    case lt::storage_moved_alert::alert_type: {   // [engine-3]
        auto *ma = static_cast<lt::storage_moved_alert *>(a);
        if (Torrent *t = find(ma->handle); t && t->naming > 0) {   // [iss-12] a step of decideNames()
            if (!t->removing)
                namingStep(*t, true, QString());
        } else if (t) {
            const QString path = QString::fromUtf8(ma->storage_path());
            t->rec.savePath = path;
            t->sharingChecked = false;   // [btfix11-618] an unshared file is unshared there too (followShared)
            t->rec.movingTo.clear();   // [del-611]
            t->rec.movingSince = 0;   // [net-611]
            t->rec.movingOwn.clear();
            t->cut.reset();
            t->syncAll = true;   // [lt-1] maybe a copy on another disk
            t->syncedInCheck.clear();
            t->st.save_path = ma->storage_path();
            for (int i : t->rec.sharedAt.keys())   // [btfix11-618]
                shareNoteFollows(*t, i);
            for (int i : t->rec.origins.keys())   // [frag-611] OctoMX moved them: their change times again
                lookOrigin(*t, i, Look::Ours);
            t->notesDirty = false;
            persistRecord(*t);
            // [net-611] a move again after a cut one: its files are checked in full there before it counts as finished
            // (the snapshots say "not finished" while Record::fullCheck is set, so the engine does not complete it first)
            t->resumeDirty = true;
            requestResume(*t);   // its folder (the resume data has one)
            bookWritten(*t);   // [i77-618] counted in its new place (no state of libtorrent may follow a move)
            if (t->rec.fullCheck) {
                qCInfo(lcBt) << "torrent" << t->id.left(8) << "is checked in full where it was moved to";
                recheck(t->id);
                t->fullCheckRunning = true;
            }
            postFor(*t, [sink = m_sink, id = t->id, path] { sink->wStorageMoved(id, path, true, QString()); });
        }
        break;
    }
    case lt::storage_moved_failed_alert::alert_type: {
        auto *ma = static_cast<lt::storage_moved_failed_alert *>(a);
        if (Torrent *t = find(ma->handle); t && t->naming > 0) {   // [iss-12] a step of decideNames()
            if (!t->removing)
                namingStep(*t, false, ma->error ? qs(ma->error.message()) : MX_TR("the folder is taken"));
        } else if (t) {
            // fail_if_exist reports a collision with an empty error code ("Success")
            if (!t->rec.movingTo.isEmpty() || t->rec.fullCheck) {   // [del-611]
                t->rec.movingTo.clear();
                t->rec.movingSince = 0;   // [net-611] it stays where its files are
                t->rec.movingOwn.clear();
                t->rec.fullCheck = false;
                persistRecord(*t);
            }
            t->cut.reset();
            bookWritten(*t);   // [i77-618] where it stayed
            QString msg = !ma->error ? MX_TR("a file of that name already exists at the target") : qs(ma->error.message());
            if (ma->file_path() && *ma->file_path()) msg += QStringLiteral(" (%1)").arg(QString::fromUtf8(ma->file_path()));
            postFor(*t, [sink = m_sink, id = t->id, msg] { sink->wStorageMoved(id, QString(), false, msg); });
        }
        break;
    }
    case lt::file_renamed_alert::alert_type: {   // [iss-12]
        auto *ra = static_cast<lt::file_renamed_alert *>(a);
        if (Torrent *t = find(ra->handle); t && t->readd && t->renaming && testSwallow("renamed"))
            break;
        onFileRenamed(ra->handle, static_cast<int>(ra->index), QString::fromUtf8(ra->new_name()), nullptr);
        break;
    }
    case lt::file_rename_failed_alert::alert_type: {   // [iss-12]
        auto *ra = static_cast<lt::file_rename_failed_alert *>(a);
        const lt::error_code ec = ra->error;
        onFileRenamed(ra->handle, static_cast<int>(ra->index), QString(), &ec);
        break;
    }
    case lt::file_error_alert::alert_type: {
        auto *ea = static_cast<lt::file_error_alert *>(a);
        if (Torrent *t = find(ea->handle)) {
            noteExportOrigin(*t, *ea);   // [btaway-618] round 8: before the repair (it may write into the file at once)
            if (partPadAsk(*t, *ea))   // [part-612] repaired: the row does not show it
                break;
            QString msg = QStringLiteral("%1: %2").arg(QString::fromUtf8(ea->filename()), qs(ea->error.message()));
            if (t->partPadTries >= 3 && ea->op == lt::operation_t::partfile_write)   // [part-612] repaired 3 times
                msg = partPadText(*t, msg);
            postFor(*t, [sink = m_sink, id = t->id, msg] { sink->wTorrentError(id, msg); });
        }
        break;
    }
    case lt::performance_alert::alert_type:
        qCDebug(lcBt).noquote() << userText(qs(a->message()));
        break;
    case lt::fastresume_rejected_alert::alert_type: {
        qCInfo(lcBt).noquote() << userText(qs(a->message()));
        // [eng-1] libtorrent checks every piece itself now: what it finds may not be synced
        if (Torrent *t = find(static_cast<lt::torrent_alert *>(a)->handle)) {
            t->resumeTrusted = false;
            t->syncAll = true;
            t->syncedInCheck.clear();
            // [readd-617] r5: one that only leaves is paused, libtorrent checks nothing (no torrent_checked_alert): the
            // files of its drop go back under their names now, then it leaves (swapSettled)
            if (t->leavingOnly && t->swap.step == Torrent::Swap::Settling)
                QTimer::singleShot(0, this, [this, id = t->id] {
                    if (Torrent *x = find(id); x && x->swap.step == Torrent::Swap::Settling)
                        swapSettled(*x);
                });
        }
        break;
    }
    case lt::metadata_failed_alert::alert_type:
    case lt::dht_bootstrap_alert::alert_type:
        qCInfo(lcBt).noquote() << userText(qs(a->message()));
        break;
    case lt::listen_succeeded_alert::alert_type: {
        auto *la = static_cast<lt::listen_succeeded_alert *>(a);
        if (la->socket_type == lt::socket_type_t::tcp || la->socket_type == lt::socket_type_t::tcp_ssl) {
            m_listen.insert(QStringLiteral("%1:%2").arg(qs(la->address.to_string())).arg(la->port));
            m_listenPort = la->port;
        }
        // [iss-10] libtorrent's sentence names our address: the same words, the address marked
        qCInfo(lcBt).noquote() << "successfully listening on" << QString::fromLatin1(lt::socket_type_name(la->socket_type))
                               << userText(QStringLiteral("%1:%2").arg(qs(la->address.to_string())).arg(la->port));
        updateStatus();
        break;
    }
    case lt::i2p_alert::alert_type: {   // [i2p-615] no SAM session: nothing listens on i2p either
        i2pListenFailed(QStringLiteral("I2P SAM session failed: %1").arg(qs(static_cast<lt::i2p_alert *>(a)->error.message())), m_clock.elapsed());
        break;
    }
    case lt::listen_failed_alert::alert_type: {
        auto *lf = static_cast<lt::listen_failed_alert *>(a);
        const QString msg = QStringLiteral("listening on %1 (%2 %3) failed: [%4] %5")
                                .arg(userText(QString::fromUtf8(lf->listen_interface())), QString::fromLatin1(lt::socket_type_name(lf->socket_type)),
                                     userText(QStringLiteral("%1:%2").arg(qs(lf->address.to_string())).arg(lf->port)),
                                     QString::fromLatin1(lt::operation_name(lf->op)), qs(lf->error.message()));
        if (lf->socket_type == lt::socket_type_t::i2p) {   // [i2p-615] not the ports' state
            i2pListenFailed(msg, m_clock.elapsed());
            break;
        }
        m_listenFailed = true;   // [lt-1]
        m_listenError = qs(lf->error.message());
        m_listenErrorPort = lf->port;
        qCWarning(lcBt).noquote() << msg;
        post([sink = m_sink, msg] { sink->wLog(QStringLiteral("BitTorrent: ") + msg); });
        break;
    }
    case lt::external_ip_alert::alert_type: {
        auto *ea = static_cast<lt::external_ip_alert *>(a);
        m_externalIp = qs(ea->external_address.to_string());
        break;
    }
    case lt::portmap_alert::alert_type:
    case lt::portmap_error_alert::alert_type: {
        // [iss-10] libtorrent's sentence names our local address: the same facts, the address marked
        QString msg;
        if (auto *pm = lt::alert_cast<lt::portmap_alert>(a)) {
            msg = QStringLiteral("successfully mapped port using %1 on %2: external port %3/%4")
                      .arg(pm->map_transport == lt::portmap_transport::natpmp ? QStringLiteral("NAT-PMP") : QStringLiteral("UPnP"),
                           userText(qs(pm->local_address.to_string())),
                           pm->map_protocol == lt::portmap_protocol::udp ? QStringLiteral("UDP") : QStringLiteral("TCP"))
                      .arg(pm->external_port);
        } else if (auto *pe = lt::alert_cast<lt::portmap_error_alert>(a)) {
            msg = QStringLiteral("could not map port using %1 on %2: %3")
                      .arg(pe->map_transport == lt::portmap_transport::natpmp ? QStringLiteral("NAT-PMP") : QStringLiteral("UPnP"),
                           userText(qs(pe->local_address.to_string())), qs(pe->error.message()));
        }
        diagAlert(a);
        qCInfo(lcBt).noquote() << msg;
        post([sink = m_sink, msg] { sink->wLog(QStringLiteral("BitTorrent: ") + msg); });
        break;
    }
    case lt::tracker_error_alert::alert_type:
    case lt::tracker_warning_alert::alert_type:
    case lt::scrape_failed_alert::alert_type: {
        // [iss-10] the torrent's id, the tracker's link and what the tracker said marked, libtorrent's error words not
        auto *ta = static_cast<lt::tracker_alert *>(a);
        QString what;
        if (auto *e = lt::alert_cast<lt::tracker_error_alert>(a))
            what = QStringLiteral("tracker error (%1 in a row): %2%3").arg(QString::number(e->times_in_row), qs(e->error.message()),
                       std::strlen(e->failure_reason()) ? QStringLiteral(", the tracker says ") + userText(QString::fromUtf8(e->failure_reason())) : QString());
        else if (auto *w = lt::alert_cast<lt::tracker_warning_alert>(a))
            what = QStringLiteral("tracker warning: ") + userText(QString::fromUtf8(w->warning_message()));
        else if (auto *f = lt::alert_cast<lt::scrape_failed_alert>(a))
            what = QStringLiteral("scrape failed: %1 %2").arg(qs(f->error.message()), userText(QString::fromUtf8(f->error_message())));
        const Torrent *t = find(ta->handle);
        qCDebug(lcBt).noquote() << "torrent" << (t ? t->id.left(8) : QStringLiteral("?")) << userText(QString::fromUtf8(ta->tracker_url())) << what;
        diagAlert(a);
        break;
    }
    case lt::tracker_reply_alert::alert_type: {
        // [iss-47] one line per torrent and answer: its id, the tracker marked, the peers it named
        auto *ta = static_cast<lt::tracker_reply_alert *>(a);
        const Torrent *t = find(ta->handle);
        qCDebug(lcBt).noquote() << "torrent" << (t ? t->id.left(8) : QStringLiteral("?")) << userText(QString::fromUtf8(ta->tracker_url()))
                                << "tracker answered:" << ta->num_peers << "peers";
        diagAlert(a);
        break;
    }
    case lt::peer_connect_alert::alert_type:        // [diag-1]
    case lt::peer_disconnected_alert::alert_type:
    case lt::peer_error_alert::alert_type:
    case lt::incoming_connection_alert::alert_type:
    case lt::dht_reply_alert::alert_type:
        diagAlert(a);
        break;
    case lt::dht_stats_alert::alert_type:   // [maps-1]
    case lt::dht_live_nodes_alert::alert_type:
        mapAlert(a);
        break;
    case lt::session_stats_alert::alert_type: {
        auto *sa = static_cast<lt::session_stats_alert *>(a);
        const auto c = sa->counters();
        const qint64 now = m_clock.elapsed();
        if (m_idxDhtNodes >= 0)
            m_dhtNodes = int(c[m_idxDhtNodes]);
        if (m_idxIncoming >= 0 && c[m_idxIncoming] > 0)
            m_incoming = true;
        if (m_idxDhtMsgIn >= 0)
            m_dhtMsgIn = qint64(c[m_idxDhtMsgIn]);
        if (m_idxDhtDropped >= 0)   // [iss-47] round 3
            m_dhtDropped = qint64(c[m_idxDhtDropped]);
        if (m_idxDhtIn >= 0) m_dhtBytesIn = qint64(c[m_idxDhtIn]);
        if (m_idxDhtOut >= 0) m_dhtBytesOut = qint64(c[m_idxDhtOut]);
        const qint64 recv = m_idxRecv >= 0 ? c[m_idxRecv] : 0;
        const qint64 sent = m_idxSent >= 0 ? c[m_idxSent] : 0;
        const qint64 recvP = m_idxRecvPayload >= 0 ? c[m_idxRecvPayload] : 0;
        const qint64 sentP = m_idxSentPayload >= 0 ? c[m_idxSentPayload] : 0;
        // [bw-2] stats come every 100 ms; the rates of the status line stay one-second figures
        const bool statusDue = m_lastRecv < 0 || now - m_lastStatsMs >= 900;
        if (statusDue && m_lastRecv >= 0 && now > m_lastStatsMs) {
            const qint64 dr = qMax<qint64>(0, recv - m_lastRecv), ds = qMax<qint64>(0, sent - m_lastSent);
            const double dt = (now - m_lastStatsMs) / 1000.0;
            m_rateDown = int(dr / dt);
            m_rateUp = int(ds / dt);
        }
        // [glue-3] the Bandwidth graph gets everything libtorrent moved (peers incl. protocol, DHT,
        // trackers) with the payload part, since the last stats alert
        auto metric = [&c](int idx) -> qint64 { return idx >= 0 ? qint64(c[idx]) : 0; };
        const qint64 otherRecv = metric(m_idxDhtIn) + metric(m_idxTrackerIn);
        const qint64 otherSent = metric(m_idxDhtOut) + metric(m_idxTrackerOut);
        const qint64 wireRecv = recv + otherRecv;
        const qint64 wireSent = sent + otherSent;
        if (m_lastWireRecv >= 0) {
            const qint64 wr = qMax<qint64>(0, wireRecv - m_lastWireRecv), ws = qMax<qint64>(0, wireSent - m_lastWireSent);
            const qint64 pr = qMax<qint64>(0, recvP - m_lastRecvPayload), ps = qMax<qint64>(0, sentP - m_lastSentPayload);
            // [bw-2] DHT and trackers find peers: counted for the graph, never charged to the limits
            const qint64 xr = qBound<qint64>(0, otherRecv - m_lastOtherRecv, wr), xs = qBound<qint64>(0, otherSent - m_lastOtherSent, ws);
            if (wr || ws)
                post([sink = m_sink, wr, ws, pr, ps, xr, xs] {
                    sink->wAccount(wr - xr, ws - xs, pr, ps);
                    sink->wAccountDiscovery(xr, xs);
                });
        }
        m_lastOtherRecv = otherRecv;
        m_lastOtherSent = otherSent;
        if (m_idxDownPeers >= 0 && m_idxUpPeers >= 0) {   // [bw-2]
            updatePacingPeers(int(metric(m_idxDownPeers)), int(metric(m_idxUpPeers)), recv);
            // [limit-616] each peer that takes data counts as one upload in the shared upload limit
            const int up = m_idxUpUnchoked >= 0 ? uploadFlows(int(metric(m_idxUpPeers)), int(metric(m_idxUpUnchoked))) : int(metric(m_idxUpPeers));
            post([sink = m_sink, up] { sink->wFlows(up); });
        }
        {   // [bw-2] held back by the limit: the shared budget gives libtorrent an equal share
            const qint64 qd = metric(m_idxLimDownBytes), qu = metric(m_idxLimUpBytes);
            if (qd > 0 || qu > 0)
                post([sink = m_sink, qd, qu] { sink->wWaiting(qd, qu); });
        }
        m_lastWireRecv = wireRecv;
        m_lastWireSent = wireSent;
        m_lastRecvPayload = recvP;
        m_lastSentPayload = sentP;
        if (statusDue) {
            m_lastRecv = recv;
            m_lastSent = sent;
            m_lastStatsMs = now;
            tellMapCounters(c);   // [maps-1]
            updateStatus();
        }
        break;
    }
    default:
        break;
    }
}

// ------------------------------------------------------------------------------------------------ periodic
void Worker::tick()
{
    if (!m_ses)
        return;
    m_ses->post_torrent_updates(kStatusFlags);   // [bw-2] session stats: m_statsTimer
    tellTraces();   // [iss-47]
    const qint64 now = m_clock.elapsed();
    retryUnwritten(false);   // [small-611]
    retryUnremoved(false);   // [readd-617] r7
    checkListening(now);   // [lt-1]
    checkI2pListening(now);   // [i2p-615]
    // [iss-9] an add alert of the library batch that never came (the alert queue was full): go on
    if (!m_libInFlight.isEmpty() && now - m_libBatchMs > 10000) {
        qCWarning(lcBt) << m_libInFlight.size() << "library seeds were not confirmed by libtorrent in 10 s, going on";
        m_libInFlight.clear();
        libraryBatchLanded();
    }
    libDhtTick(now);     // [iss-47] round 3
    applyDhtBudget();
    watchLeaving(false);   // [readd-617]
    lookHeldFolders(now);   // [btaway-618]
    QStringList toRemove;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.inSession || t.removing)
            continue;
        if (t.pauseByMs >= 0)   // [seed-611]
            pauseWaited(t, now >= t.pauseByMs);
        // [net-3] libtorrent refreshes the status of a torrent only when it changes: an idle seed's seeding
        // time would never reach bt/seedTimeLimitMin. Look at it every 10 s while such a limit is set
        if (m_cfg.seedTimeLimitMin > 0 && t.haveStatus && t.st.is_seeding && !(t.st.flags & lt::torrent_flags::paused)
            && now - t.lastSeedLookMs > 10000) {
            t.lastSeedLookMs = now;
            t.st = t.h.status(kStatusFlags);
        }
        findPeersNow(t, now);   // [lt-1]
        noteOrigins(t, now);   // [frag-611]
        bookIfMissing(t);   // [i77-618] one the book lost (an add of its id that left after it)
        swapLookAway(t, now);   // [frag-611] D2: a drop that waits for a folder
        noteDataDrive(t, now);   // [btaway-618]
        if (t.waitingWish && (!wishInFlight(t) || QDateTime::currentMSecsSinceEpoch() - t.waitingSinceMs > 10000)) {   // [iss-47] round 3
            t.waitingWish = false;
            applyWanted(t, t.waitingWanted);
            requestResume(t);
        }
        enforceSeedLimits(t);
        checkSharing(t);   // [net-3] a torrent restored or finished since the last shared list
        if (t.rec.seedLimitReached && m_cfg.seedLimitAction == QLatin1String("remove") && t.haveStatus
            && t.st.is_seeding && t.rec.seededPath.isEmpty() && !t.rec.noRow)   // [seed-611] no row to remove: held
            toRemove << t.id;
        // resume data for torrents that changed (piece progress) at most every 30 s via periodicSave;
        // structural changes (pause/priorities/trackers) are saved within ~1 s
        if (t.resumeDirty && now - t.lastResumeMs > 1000 && !(t.haveStatus && needSave(t.st) && now - t.lastResumeMs < 30000))
            requestResume(t);
    }
    for (const QString &id : toRemove) {
        qCInfo(lcBt) << "seed limit reached, removing" << id;
        removeTorrent(id, false);
    }
}

// [iss-47] round 3 ---------------------------------------------------------- library seeds on the DHT
// A shared file seeded as a torrent is announced on the DHT by this worker, one at a time, never more often than one
// every kLibDhtMinGapMs: 30 a minute. With few of them each comes every 15 minutes, as libtorrent does it; with more,
// one round takes longer (1,200: 40 minutes, 5,000: 2 hours 47 minutes, 20,000: 11 hours 7 minutes). Why 30: a DHT
// node keeps an announced peer for 30 to 45 minutes (libtorrent: 45), so 1,200 seeds, the size that was reported, stay
// findable all the time; and 30 announces a minute send at most 3.3 KB/s (an announce on the internet is 20 to 50
// get_peers queries of 104 bytes and 8 announce_peer of 161: 3.4 to 6.5 KB), well inside the DHT's budget, whose
// default (8,000 B/s) then stays free for answers (applyDhtBudget). A seed that does not run (paused, its file not
// shared or its folder away) lets its turn pass without using it. The user's own torrents are libtorrent's: they keep
// its schedule and are announced at once when they start (findPeersNow)
namespace {
constexpr qint64 kLibDhtMinGapMs = 2000;
constexpr qint64 kLibDhtRoundMs = 15 * 60 * 1000;
constexpr int kAnswersBps = 8000;          // what the DHT's budget keeps for answers: libtorrent's whole default
constexpr int kAnnounceBytes = 8000;       // one announce, at most (6.5 KB measured from the messages, rounded up)
constexpr int kUpkeepBps = 1000;           // the routing table's own refresh and pings
} // namespace

qint64 Worker::libDhtGapMs() const
{
    const qint64 n = qint64(m_libDht.size());
    return n > 0 ? qMax(kLibDhtMinGapMs, kLibDhtRoundMs / n) : 0;
}

void Worker::libDhtJoin(Torrent &t)
{
    if (m_libDhtIds.contains(t.id))   // also one removed and added again: its place is kept
        return;
    m_libDhtIds.insert(t.id);
    m_libDht.push_back(t.id);
    // its turn as counted now: after the ones before it
    const qint64 wait = qMax<qint64>(0, m_libDhtNextMs - m_clock.elapsed()) + libDhtGapMs() * qint64(m_libDht.size() - 1);
    t.rec.trace.libDueMs = QDateTime::currentMSecsSinceEpoch() + wait;
    t.traceTold = false;   // told, not saved: the turn is counted anew at every start
}

void Worker::libDhtTick(qint64 nowMs)
{
    if (!m_online || !m_cfg.dht || m_dhtNodes <= 0 || m_libDht.empty() || nowMs < m_libDhtNextMs)
        return;
    for (size_t tries = m_libDht.size(); tries > 0 && !m_libDht.empty(); --tries) {
        const QString id = m_libDht.front();
        m_libDht.pop_front();
        Torrent *t = find(id);
        if (!t || t->removing || !quietSeed(*t)) {   // gone: out of the turns. [seed-611] or its row is back
            m_libDhtIds.remove(id);
            continue;
        }
        m_libDht.push_back(id);
        const bool runs = t->inSession && t->haveStatus && t->st.is_seeding && !(t->st.flags & lt::torrent_flags::paused)
                          && !isChecking(t->st.state);
        if (!runs)
            continue;
        // as libtorrent announces a torrent (torrent::dht_announce): as a seed, with the port of announce_port, else
        // the one the packet comes from while incoming uTP is on, else the listen port (port 0: the node takes it)
        lt::dht::announce_flags_t flags = lt::dht::announce::seed;
        const int port = m_cfg.announcePort > 0 ? m_cfg.announcePort : 0;
        if (port == 0 && currentPack().get_bool(lt::settings_pack::enable_incoming_utp))
            flags |= lt::dht::announce::implied_port;
        t->st.info_hashes.for_each([&](const lt::sha1_hash &ih, lt::protocol_version) { m_ses->dht_announce(ih, port, flags); });
        const qint64 gap = libDhtGapMs();
        m_libDhtNextMs = nowMs + gap;
        const qint64 epoch = QDateTime::currentMSecsSinceEpoch();
        t->rec.trace.libAnnouncedMs = epoch;
        t->rec.trace.libDueMs = epoch + gap * qint64(m_libDht.size());
        noteTrace(*t);
        return;
    }
}

// libtorrent answers other nodes only while its DHT send budget is not spent, and its own queries take from it too:
// the budget is what is kept for answers plus what this session's announces may send
void Worker::applyDhtBudget()
{
    if (!m_ses || !m_online || !m_cfg.dht)
        return;
    int own = 0;
    for (const auto &kv : m_t)
        own += !kv.second.removing && !quietSeed(kv.second);   // [seed-611]
    const qint64 libPerMin = m_libDht.empty() ? 0 : 60000 / libDhtGapMs();
    const int budget = int(kAnswersBps + kUpkeepBps + libPerMin * kAnnounceBytes / 60 + qint64(own) * kAnnounceBytes * 1000 / kLibDhtRoundMs);
    if (m_dhtBudgetBps > 0 && qAbs(budget - m_dhtBudgetBps) < 500)
        return;
    lt::settings_pack p;
    p.set_int(lt::settings_pack::dht_upload_rate_limit, budget);
    m_ses->apply_settings(std::move(p));
    if (m_dhtBudgetBps < 0)
        qCInfo(lcBt) << "DHT send budget" << budget << "B/s:" << m_libDht.size() << "library seeds take turns," << own << "own torrents";
    m_dhtBudgetBps = budget;
}

// [lt-1] libtorrent looks for peers on the DHT one torrent after the other, 15 minutes for all of them: a
// new download (a magnet link has nothing else to find its metadata with) waited for its turn behind every
// seed, minutes with a thousand of them. A running download without peers asks at once, then after 1, 2,
// 4, 8 and every 15 minutes
void Worker::findPeersNow(Torrent &t, qint64 nowMs)
{
    if (!m_online || !m_cfg.dht || m_dhtNodes <= 0 || quietSeed(t) || !t.haveStatus)   // [seed-611]
        return;
    if ((t.st.flags & lt::torrent_flags::paused) || isChecking(t.st.state) || (t.ti && t.ti->priv())) {
        t.seedAnnounced = false;
        return;
    }
    // [iss-47] round 3: the user's own seed is announced as soon as it runs. libtorrent puts every torrent that starts
    // into one queue and takes one from it every 0.75 s with 1,200 torrents: a seed of the user waited behind every
    // library seed of the start (they are in that queue too, and only skipped when their turn comes)
    if (t.st.is_finished) {
        if (!t.seedAnnounced) {
            t.seedAnnounced = true;
            t.h.force_dht_announce();
        }
        return;
    }
    if (t.st.num_peers > 0) {
        t.dhtAsks = 0;
        t.nextDhtAskMs = qMax(t.nextDhtAskMs, nowMs + 60000);
        return;
    }
    if (nowMs < t.nextDhtAskMs)
        return;
    t.nextDhtAskMs = nowMs + qMin<qint64>(15, 1 << qMin(t.dhtAsks, 4)) * 60000;
    ++t.dhtAsks;
    t.h.force_dht_announce();
}

// [lt-1] the port cannot be used (another program, or reserved by the system): libtorrent gives up for
// good, and without a listen socket there is no DHT and no tracker announce. Another port then
void Worker::checkListening(qint64 nowMs)
{
    if (!m_online || nowMs - m_listenSinceMs < 3000 || currentPack().get_str(lt::settings_pack::listen_interfaces).empty())
        return;
    if (!m_listenFailed)
        return;
    m_listenFailed = false;   // set again when the other port fails too
    if (m_ses->is_listening())
        return;
    const int port = pickListenPort(m_cfg.bindAddresses, m_cfg.ipv6);
    m_listenSinceMs = nowMs;
    if (port <= 0) {
        m_listenFailed = true;
        m_listenSinceMs = nowMs + 27000;
        return;
    }
    const QString msg = QStringLiteral("cannot listen on port %1 (%2), using port %3 until the next start").arg(QString::number(m_port), m_listenError, QString::number(port));
    qCWarning(lcBt).noquote() << msg;
    post([sink = m_sink, msg] { sink->wLog(QStringLiteral("BitTorrent: ") + msg); });
    m_port = port;
    applySettingsNow();
}

void Worker::i2pListenFailed(const QString &msg, qint64 nowMs)
{
    qCInfo(lcBt).noquote() << msg;
    // [i2p-616] the old session's acceptor and the old session itself end within moments of a reopen the user made
    if (m_i2pUserReopenSpare > 0 && nowMs - m_i2pUserReopenMs < kI2pUserReopenGraceMs) {
        --m_i2pUserReopenSpare;
        return;
    }
    m_i2pListenLastFailMs = nowMs;
    if (++m_i2pListenFails < 3 || m_i2pListenTold)
        return;
    m_i2pListenTold = true;
    const QString line = msg + QStringLiteral(" (again and again: I2P peers cannot connect to us; tried again at most every minute)");
    qCWarning(lcBt).noquote() << line;
    post([sink = m_sink, line] { sink->wLog(QStringLiteral("BitTorrent: ") + line); });
}

// [i2p-615] no failure for longer than libtorrent's longest wait (60 s) and some: its acceptor waits for peers
void Worker::checkI2pListening(qint64 nowMs)
{
    if (m_i2pListenFails == 0 || nowMs - m_i2pListenLastFailMs < 150000)
        return;
    m_i2pListenFails = 0;
    if (!m_i2pListenTold)
        return;
    m_i2pListenTold = false;
    if (currentPack().get_str(lt::settings_pack::i2p_hostname).empty())   // I2P went away: nothing listens, nothing to tell
        return;
    const QString line = QStringLiteral("listening on i2p works again");
    qCInfo(lcBt).noquote() << line;
    post([sink = m_sink, line] { sink->wLog(QStringLiteral("BitTorrent: ") + line); });
}

// [iss-47] the seeding limits, counted from the last time the user let a torrent they had stopped seed again
bool Worker::seedLimitHolds(const Torrent &t, const lt::torrent_status &st) const
{
    if (m_cfg.seedRatioLimit > 0) {
        const qint64 base = qMax<qint64>(1, st.total_wanted);
        if (double(st.all_time_upload - t.rec.seedBaseUpload) / double(base) >= m_cfg.seedRatioLimit)
            return true;
    }
    return m_cfg.seedTimeLimitMin > 0
           && std::chrono::duration_cast<std::chrono::seconds>(st.seeding_duration).count() - t.rec.seedBaseSecs
                  >= qint64(m_cfg.seedTimeLimitMin) * 60;
}

// [iss-47] the limits were changed in Settings: a torrent the old limit stopped seeds again when the new one is not
// reached (a higher limit, or none); a lower one keeps it stopped
void Worker::releaseSeedLimits()
{
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.inSession || t.removing || !t.rec.seedLimitReached)
            continue;
        if (seedLimitHolds(t, t.haveStatus ? t.st : t.h.status(kStatusFlags)))
            continue;
        t.rec.seedLimitReached = false;
        persistRecord(t);
        if (t.rec.notShared || t.rec.seedPaused || !m_cfg.seedCompleted) {
            qCInfo(lcBt) << "seed limit of" << t.id << "no longer reached, but it does not seed:"
                         << (t.rec.notShared ? "not shared" : t.rec.seedPaused ? "paused by the user" : "seeding is off");
        } else {
            qCInfo(lcBt) << "seed limit of" << t.id << "no longer reached: it seeds again";
            // [btfix11-618] a finished one marked Paused was paused by the engine for its check (an unclean stop) while the limit
            // held it; the user's own pause of its seeding is seedPaused, asked above
            if (t.stoppedFor != Torrent::Stopped::Paused || reallyFinished(t))
                t.stoppedFor = Torrent::Stopped::No;
            runAgain(t, "the seed limits");
        }
        t.resumeDirty = true;
        refreshSoon(t.id);
    }
}

void Worker::enforceSeedLimits(Torrent &t)
{
    if (!t.haveStatus || t.rec.seedLimitReached || !t.rec.seededPath.isEmpty())
        return;
    if (!t.st.is_seeding || (t.st.flags & lt::torrent_flags::paused))
        return;
    if (!seedLimitHolds(t, t.st))
        return;
    t.rec.seedLimitReached = true;
    persistRecord(t);
    if (m_cfg.seedLimitAction != QLatin1String("remove") || t.rec.noRow) {   // [seed-611]
        qCInfo(lcBt) << "seed limit reached, pausing" << t.id;
        pauseTellingTrackers(t, [](const Torrent &x) { return x.rec.seedLimitReached; }, Torrent::Stopped::SeedLimit);   // [seed-611]
        t.resumeDirty = true;
    }
}

// ------------------------------------------------------------------------------------------------ snapshots
// [engine-4] where the swarm's peers come from, for the Transfers tree: DHT, each tracker, PEX, LSD
// and the web seeds of the torrent (TorrentSnapshot::channels)
void Worker::refreshChannels(Torrent &t, qint64 nowMs, const std::vector<lt::peer_info> &peers)
{
    t.channels.clear();
    if (!t.inSession)
        return;
    int fromDht = 0, fromTracker = 0, fromPex = 0, fromLsd = 0, webConnected = 0;
    for (const lt::peer_info &pi : peers) {
        if (pi.source & lt::peer_info::dht) ++fromDht;
        if (pi.source & lt::peer_info::tracker) ++fromTracker;
        if (pi.source & lt::peer_info::pex) ++fromPex;
        if (pi.source & lt::peer_info::lsd) ++fromLsd;
        if (pi.connection_type == lt::peer_info::web_seed || pi.connection_type == lt::peer_info::http_seed) ++webConnected;
    }
    // [lang-1] review 2: a host name is the tracker's or the web seed's own, every other name a text of ours
    auto row = [](const QString &name, const QString &conn, const TypedText &status, Net net = Net::BitTorrent, bool host = false) {
        TransferSource r;
        r.net = net;
        r.user.net = net;
        r.user.name = name;
        r.ownName = !host;
        r.connection = conn;
        r.ownConnection = true;
        r.statusText = status;
        return r;
    };
    const bool paused = (t.st.flags & lt::torrent_flags::paused) != lt::torrent_flags_t{};
    if (m_cfg.dht) {
        TypedText st;
        if (!m_online || paused) st = MX_TT("Idle");
        else if (fromDht > 0) st = MX_TN("%n peer connected", "%n peers connected", fromDht);
        else if (m_dhtNodes > 0) st = MX_TT("Waiting for Network Reply... (%1)").arg(typedNoun(m_dhtNodes, MX_TR("node")));
        else st = MX_TT("Connecting to the DHT...");
        t.channels << row(QStringLiteral("DHT"), QStringLiteral("DHT"), st);
    }
    // tracker states change slowly; asking libtorrent for them is a round trip to its thread
    if (t.trackerRows.isEmpty() || nowMs - t.lastTrackersMs >= 5000) {
        t.lastTrackersMs = nowMs;
        t.trackerRows.clear();
        t.webSeeds.clear();
        if (t.ti && m_cfg.webSeeds)
            for (const std::string &w : t.h.url_seeds())
                t.webSeeds << qs(w);
        t.diag.trackers.clear();   // [diag-1]
        int n = 0;
        const int wtBlocked = webtorrentBlocked(m_cfg);   // [wt-617]
        for (const lt::announce_entry &ae : t.h.trackers()) {
            if (++n > 12) break;
            const QString url = qs(ae.url);
            QString host = QUrl(url).host();
            if (host.isEmpty()) host = url.left(40);
            // [wt-617] a WebTorrent tracker while WebTorrent cannot be used: its row says so; it is no tracker the
            // Connection Test looks at (nor looks up)
            if (wtBlocked && isWebTorrentTracker(url)) {
                t.trackerRows << row(host, MX_TR("Tracker"),
                                     wtBlocked == Tracker::ProxySet
                                         //: Transfers, a torrent's tracker row: a WebTorrent tracker (ws://, wss://) is not asked while a proxy is set
                                         ? MX_TT("Not used while a proxy is set")
                                         //: Transfers, a torrent's tracker row: a WebTorrent tracker (ws://, wss://) is not asked, WebTorrent is switched off in Settings
                                         : MX_TT("Not used: WebTorrent is off"),
                                     Net::BitTorrent, true);
                continue;
            }
            bool updating = false, working = false, contacted = false;
            int seeds = -1, leechers = -1, fails = 0;
            QString err;
            for (const lt::announce_endpoint &ep : ae.endpoints) {
                const lt::announce_infohash &ih = ep.info_hashes[lt::protocol_version::V1];
                fails = qMax(fails, int(ih.fails));
                updating = updating || ih.updating;
                if (ih.start_sent) contacted = true;
                if (ih.start_sent && ih.fails == 0) working = true;
                if (ih.last_error && err.isEmpty()) err = qs(ih.message.empty() ? ih.last_error.message() : ih.message);
                seeds = qMax(seeds, ih.scrape_complete);
                leechers = qMax(leechers, ih.scrape_incomplete);
            }
            TypedText st;
            if (working) {
                st = (seeds >= 0 || leechers >= 0) ? MX_TT("Working (%1, %2)").arg(typedNoun(qMax(0, seeds), MX_TR("seed"))).arg(typedNoun(qMax(0, leechers), MX_TR("peer")))
                                                   : MX_TT("Working");
            } else if (updating) {
                st = MX_TT("Waiting for Network Reply...");
            } else if (!err.isEmpty()) {
                st = MX_TT("Unavailable (%1)").user(err.left(60));   // the tracker's or libtorrent's words
            } else {
                st = contacted ? MX_TT("Not working") : MX_TT("Not contacted yet");
            }
            t.trackerRows << row(host, MX_TR("Tracker"), st, Net::BitTorrent, true);
            // [diag-1]
            TrackerDiag td = t.trk.value(url);
            td.host = host;
            td.url = url;
            td.contacted = contacted || td.contacted;
            td.working = working;
            td.updating = updating;
            td.fails = fails;
            td.seeds = seeds;
            td.leechers = leechers;
            if (td.error.isEmpty()) td.error = err.left(80);
            if (working) {   // one endpoint answered (an IPv6 one failing is no problem)
                td.dnsFailed = false;
                td.error.clear();
            }
            t.diag.trackers << td;
        }
    }
    t.channels << t.trackerRows;
    if (fromTracker > 0 && !t.trackerRows.isEmpty())
        t.channels.last().statusText = MX_TT("%1, %2 via trackers").arg(t.channels.last().statusText.toTyped()).arg(typedNoun(fromTracker, MX_TR("peer")));   // [lang-1] review 2
    if (fromPex > 0)
        t.channels << row(MX_TR("Peer exchange"), QStringLiteral("PEX"), MX_TN("%n peer connected", "%n peers connected", fromPex));
    if (fromLsd > 0)
        t.channels << row(MX_TR("Local peers"), QStringLiteral("LSD"), MX_TN("%n peer connected", "%n peers connected", fromLsd));
    if (t.ti && webConnected == 0 && m_cfg.webSeeds) {
        int n = 0;
        for (const QString &url : std::as_const(t.webSeeds)) {
            if (++n > 6) break;
            const QString host = QUrl(url).host().isEmpty() ? url.left(40) : QUrl(url).host();
            t.channels << row(host, MX_TR("Web seed"), paused ? MX_TT("Idle") : MX_TT("Not connected"), Net::Http, true);
        }
    }
}

void Worker::refreshPeers(Torrent &t, qint64 nowMs, QList<TransferInfo> &upChanged, QSet<QString> &seenUp)
{
    t.sources.clear();
    std::vector<lt::peer_info> peers;
    if (t.inSession && t.st.num_peers > 0)
        t.h.get_peer_info(peers);
    refreshChannels(t, nowMs, peers);
    {   // [diag-1] what the connected peers do for us
        TorrentDiag &dg = t.diag;
        dg.connectedNow = dg.seedsConnected = dg.chokingUs = dg.interesting = dg.slowPeers = 0;
        dg.fromPex = dg.fromLsd = 0;
        t.encPeers = t.plainPeers = t.utpPeers = 0;
        for (const lt::peer_info &pi : peers) {
            if (pi.flags & (lt::peer_info::connecting | lt::peer_info::handshake)) continue;
            // [enc-1] web seeds are HTTP; [wt-617] a WebRTC peer is neither: its data channel is always encrypted (DTLS)
            if (pi.connection_type == lt::peer_info::standard_bittorrent && !(pi.flags & lt::peer_info::rtc_socket)) {
                if (pi.flags & (lt::peer_info::rc4_encrypted | lt::peer_info::plaintext_encrypted)) ++t.encPeers;
                else ++t.plainPeers;
                if (pi.flags & lt::peer_info::utp_socket) ++t.utpPeers;
            }
            ++dg.connectedNow;
            if (pi.flags & lt::peer_info::seed) ++dg.seedsConnected;
            if (pi.flags & lt::peer_info::interesting) {
                ++dg.interesting;
                if (pi.flags & lt::peer_info::remote_choked) ++dg.chokingUs;
                else if (pi.down_speed < 2048) ++dg.slowPeers;
            }
            if (pi.source & lt::peer_info::pex) ++dg.fromPex;
            if (pi.source & lt::peer_info::lsd) ++dg.fromLsd;
        }
    }
    if (peers.empty())
        return;
    const QByteArray btih = QByteArray::fromHex(t.id.toLatin1());
    for (const lt::peer_info &pi : peers) {
        const bool overI2p = bool(pi.flags & lt::peer_info::i2p_socket);   // [i2p-1] no IP address: the hash of its I2P address
        const QString addr = overI2p ? QString::fromLatin1(QByteArray(pi.i2p_destination().data(), 8).toHex()) + QStringLiteral(".i2p:0")
                                     : endpointString(qs(pi.remote_endpoint().address().to_string()), pi.remote_endpoint().port());
        TransferSource src;
        src.net = Net::BitTorrent;
        src.user.net = Net::BitTorrent;
        src.user.id = addr;
        src.user.address = addr;
        src.client = qs(pi.client);
        src.user.name = src.client.isEmpty() ? addr : src.client;
        if (pi.connection_type == lt::peer_info::web_seed || pi.connection_type == lt::peer_info::http_seed) {
            src.net = Net::Http;   // [engine-4] a web seed is an HTTP server, listed as such
            src.user.net = Net::Http;
            src.user.name = MX_TR("Web seed %1").arg(outsideText(addr));
            src.ownName = true;   // [lang-1]
        }
        src.bytes = pi.total_download;
        src.rateBps = pi.down_speed;
        // [wt-617] a WebTorrent peer (a browser or another client over WebRTC): its address is the one of the ICE candidate in use
        QString conn = overI2p ? QStringLiteral("I2P") : (pi.flags & lt::peer_info::rtc_socket) ? QStringLiteral("WebRTC")
                       : (pi.flags & lt::peer_info::utp_socket) ? QStringLiteral("uTP") : QStringLiteral("TCP");
        if (pi.flags & (lt::peer_info::rc4_encrypted | lt::peer_info::plaintext_encrypted))
            conn = MX_TR("%1 (encrypted)").arg(conn);   // [lang-1] review 2: one text
        src.connection = conn;
        src.ownConnection = true;
        // [core-5] the original WinMX wording of the Transfers window (UI_SPEC 8.7), not libtorrent states
        if (pi.flags & lt::peer_info::connecting)
            src.statusText = MX_TT("Connecting to Remote User");
        else if (pi.flags & lt::peer_info::handshake)
            src.statusText = MX_TT("Connected, Negotiating...");
        else if (pi.down_speed > 0)
            src.statusText = MX_TT("Transferring");
        else if ((pi.flags & lt::peer_info::interesting) && (pi.flags & lt::peer_info::remote_choked))
            src.statusText = MX_TT("Remotely Queued");
        else if (pi.flags & lt::peer_info::interesting)
            src.statusText = MX_TT("Waiting for Network Reply...");
        else if (pi.flags & lt::peer_info::seed)
            src.statusText = MX_TT("Connected (complete source)");
        else
            src.statusText = MX_TT("Connected, Negotiating...");
        t.sources.append(src);

        // uploads: one row per peer currently receiving data from us
        const QString uid = QStringLiteral("bt:%1:%2").arg(t.id, addr);
        auto it = m_up.find(uid);
        // [engine-4] payload only: protocol chatter (handshake, bitfield, keep-alives) is no upload row
        // [core-5] a reconnect of the same peer starts libtorrent's counter again; [iss-1] libtorrent starts it at
        // what it sent the peer before, in whole KiB (peer_list.cpp, prev_amount_upload): only a counter below
        // that is a new one
        const bool reset = it != m_up.end() && pi.total_upload < (it->second.lastTotal & ~qint64(1023));
        const bool active = pi.payload_up_speed > 0
                            || (it != m_up.end() && (reset ? pi.total_upload > 0 : pi.total_upload > it->second.lastTotal));
        if (it == m_up.end() && !active)
            continue;
        if (it == m_up.end()) {
            it = m_up.emplace(uid, UpRow{}).first;
            TransferInfo &ti = it->second.info;
            ti.id = m_upMem.newId(uid);   // [iss-1] never the id of an ended row the core may still show
            ti.isUpload = true;
            // the same connection goes on, or libtorrent continues the counter of the peer's last link (in KiB):
            // only what follows
            it->second.base = m_upMem.takeBase(uid, pi.total_upload);
            ti.added = QDateTime::currentDateTime();
            ti.networks = {Net::BitTorrent};
            ti.hashes.btih = btih;
        }
        UpRow &row = it->second;
        if (reset)
            row.base += row.lastTotal;
        row.peerSeed = bool(pi.flags & lt::peer_info::seed);
        row.peerProgressPpm = pi.progress_ppm;
        row.peerRateBps = pi.payload_up_speed;   // what we sent it: a lower bound of its download speed
        row.lastSeenMs = nowMs;
        seenUp.insert(uid);
        if (active)
            row.lastActiveMs = nowMs;
        // [iss-1] a peer that still wants pieces from us keeps its row while we send it nothing (our
        // choker gives the upload slots to other peers in turn, it asks the other seeds for a while):
        // it waits for its next turn, as the queued uploads of the other networks
        const bool wants = bool(pi.flags & lt::peer_info::remote_interested);
        const bool chokedByUs = bool(pi.flags & lt::peer_info::choked);
        if (wants)
            row.lastWantedMs = nowMs;
        TransferInfo &ti = row.info;
        ti.name = torrentName(t);   // [iss-12] renamed: the name on the disk
        ti.savePath = qs(t.st.save_path);
        ti.size = t.ti ? t.ti->total_size() : 0;
        ti.isBundle = t.ti && t.ti->num_files() > 1;
        const qint64 before = ti.done;
        const int beforeRate = ti.rateUpBps, beforeDown = ti.rateDownBps;
        const TransferState beforeState = ti.state;
        ti.done = row.base + pi.total_upload;   // [core-5] every byte sent to this peer, not 0 after a reconnect
        ti.rateUpBps = pi.payload_up_speed;
        ti.rateDownBps = pi.payload_down_speed;   // [iss-48] how fast this peer sends to us (its Down Speed in the uploads list)
        if (pi.payload_up_speed <= 0 && wants && chokedByUs) {
            ti.state = TransferState::Queued;
            ti.statusText = MX_TT("Queued");
        } else {
            ti.state = TransferState::Transferring;
            ti.statusText = pi.payload_up_speed > 0 ? MX_TT("Uploading") : MX_TT("Uploading (waiting)");
        }
        ti.peer = src.user;
        TransferSource us = src;
        us.bytes = ti.done;
        us.rateBps = pi.payload_up_speed;
        us.statusText = ti.statusText;
        ti.sources = {us};
        ti.sourcesTotal = ti.sourcesActive = 1;
        row.lastTotal = pi.total_upload;
        if (!row.announced || before != ti.done || beforeRate != ti.rateUpBps || beforeDown != ti.rateDownBps || beforeState != ti.state) {
            row.announced = true;
            upChanged.append(ti);
        }
    }
}

void Worker::sweepUploads(qint64 nowMs, const QSet<QString> &refreshed, const QSet<QString> &seenUp,
                          QList<TransferInfo> &upChanged)
{
    QStringList finished;
    for (auto it = m_up.begin(); it != m_up.end();) {
        const QString &uid = it->first;
        const QString tid = uid.section(QLatin1Char(':'), 1, 1);
        const bool gone = refreshed.contains(tid) && !seenUp.contains(uid);
        // [iss-1] idle: nothing sent for 15 s and the peer does not want anything more from us
        const bool idle = nowMs - qMax(it->second.lastActiveMs, it->second.lastWantedMs) > 15000;
        if (gone || idle) {
            // [core-5] a sensible end state with the real byte count: the peer got (or has) the
            // whole file: "Complete"; it left or stopped asking halfway: "Disconnected" /
            // "Stopped (Idle)". An upload that never sent a byte leaves no row (UploadTracker).
            TransferInfo fin = it->second.info;
            // a peer that finishes drops the link at once (two seeds have nothing to say), often
            // before our next look: it counts as finished when the rest of the torrent fitted, at
            // the speed it was downloading, into the time since we last saw it
            const UpRow &ur = it->second;
            const qint64 remaining = fin.size > 0 ? fin.size * qint64(1000000 - qBound(0, ur.peerProgressPpm, 1000000)) / 1000000 : -1;
            const bool finishedAndLeft = gone && remaining >= 0 && ur.peerRateBps > 0
                                         && remaining <= qint64(ur.peerRateBps) * qMax<qint64>(1000, nowMs - ur.lastSeenMs) / 1000 * 2;
            fin.rateUpBps = 0;
            fin.etaSec = -1;
            if (!fin.sources.isEmpty())
                fin.sources.first().rateBps = 0;
            if ((fin.size > 0 && fin.done >= fin.size) || it->second.peerSeed || finishedAndLeft) {
                fin.state = TransferState::Completed;
                fin.statusText = transferStateTyped(TransferState::Completed);
            } else {
                fin.state = TransferState::Cancelled;
                fin.statusText = gone ? MX_TT("Disconnected") : MX_TT("Stopped (Idle)");
            }
            if (!fin.sources.isEmpty())
                fin.sources.first().statusText = fin.statusText;
            upChanged.append(fin);
            finished << fin.id;
            // the peer may still be connected (it stopped wanting pieces), or come back (libtorrent keeps its
            // counter): the bytes of this row are not counted again by the next one
            m_upMem.ended(uid, it->second.lastTotal);
            it = m_up.erase(it);
        } else {
            ++it;
        }
    }
    if (!upChanged.isEmpty() || !finished.isEmpty())
        post([sink = m_sink, upChanged, finished] { sink->wUploads(upChanged, finished); });
    upChanged.clear();
}

// [ui-i] the pieces libtorrent is receiving right now: in its download queue with at least one block
// requested from a peer (or web seed) or being written; a partial piece nobody sends is not
void Worker::refreshQueue(Torrent &t)
{
    const bool running = t.inSession && t.ti && t.st.has_metadata && m_online && !(t.st.flags & lt::torrent_flags::paused)
                         && !t.st.is_seeding && !isChecking(t.st.state);
    if (!running) {
        t.downloading.clear();
        return;
    }
    const int n = t.ti->num_pieces();
    QBitArray bits(n);
    std::vector<lt::partial_piece_info> q;
    t.h.get_download_queue(q);
    for (const lt::partial_piece_info &pp : q) {
        const int p = int(static_cast<int>(pp.piece_index));
        if (p >= 0 && p < n && (pp.requested > 0 || pp.writing > 0))
            bits.setBit(p);
    }
    t.downloading = bits;
}

TorrentSnapshot Worker::makeSnapshot(Torrent &t, bool withFiles)
{
    // [frag-611] out of the session for a moment (a drop of files): as it was just before
    if ((t.swap.step == Torrent::Swap::Removing || t.swap.step == Torrent::Swap::Adding) && t.swap.lastSnap) {
        TorrentSnapshot s = *t.swap.lastSnap;
        s.dropSerial = t.lastDropSerial;
        s.dropRunning = true;
        return s;
    }
    // [i77-618] what fileOrigins answers on the window's thread, counted after each snapshot: the window never sees a
    // snapshot newer than that count
    struct Book {
        Worker *w;
        Torrent &t;
        ~Book() { w->bookWritten(t); }
    } book{this, t};
    TorrentSnapshot s;
    const lt::torrent_status &st = t.st;
    // [iss-12] paused only while a rename moves its files: shown as it was
    lt::torrent_flags_t flags = st.flags;
    if (t.renaming && t.renaming->heldPause) {
        flags &= ~lt::torrent_flags::paused;
        if (t.renaming->wasAuto)
            flags |= lt::torrent_flags::auto_managed;
    }
    s.unsureHeld = t.unsureHold;   // [btfix11-618] (L)
    s.notShared = t.rec.notShared;
    s.refusedFiles = t.refused;
    if (t.unsureHold) {   // [i77c-618] held for a moment (holdUnsure): shown as it was
        if (t.unsureRan)
            flags &= ~lt::torrent_flags::paused;
        if (t.unsureAuto)
            flags |= lt::torrent_flags::auto_managed;
    }
    if (t.guard.judged) {   // [ghost-618] r4 held by the guard: shown as it was (the guard's hold is not the user's pause)
        if (t.guard.paused)
            flags &= ~lt::torrent_flags::paused;
        if (t.guard.autoManaged)
            flags |= lt::torrent_flags::auto_managed;
    }
    // [i2p-1] running in the normal session (announced, peers may have seen its pieces): it can no longer
    // become "only"; noted on the disk at once
    if (!m_cfg.i2pOnly && t.rec.notRun && t.haveStatus && t.inSession && !(st.flags & lt::torrent_flags::paused)) {
        t.rec.notRun = false;
        persistRecord(t);
    }
    s.ranOpenly = !m_cfg.i2pOnly && !t.rec.notRun;
    s.id = t.id;
    s.added = t.rec.added;
    s.checksDone = t.checksDone;   // [ver-1]
    // [crashlie-618] r2: a check of its files planned, running, or asked for after the one running
    s.checkPending = t.fullCheckRunning || t.checkRunning || t.recheckAfterCheck || isChecking(st.state);
    if (t.drop.step == Torrent::Drop::Released) {   // [after-files]
        s.dropReleased = t.drop.files;
        s.dropContent = t.drop.content;   // [after2]
    }
    if (t.swap.step == Torrent::Swap::Released) {   // [frag-611] bt_drop.cpp
        s.dropReleased = t.swap.files;
        s.dropContent = t.swap.content;
    }
    s.dropRunning = t.drop.step != Torrent::Drop::None || t.swap.step != Torrent::Swap::None;   // [frag-611]
    s.dropSerial = t.lastDropSerial;
    putCut(t, s);   // [net-611]
    if (isChecking(st.state)) s.checkPpm = int(st.progress_ppm);
    s.name = !st.name.empty() ? qs(st.name) : (t.ti ? qs(t.ti->name()) : t.rec.name);
    if (s.name.isEmpty())
        s.name = t.id;
    s.savePath = !st.save_path.empty() && !t.naming ? qs(st.save_path) : t.rec.savePath;   // [iss-12] decideNames() moves it for a moment
    s.hasMetadata = t.ti && t.ti->is_valid();
    if (s.hasMetadata) {
        const lt::torrent_info &ti = *t.ti;
        s.pieceLength = ti.piece_length();
        s.numPieces = ti.num_pieces();
        s.have.resize(s.numPieces);
        if (int(st.pieces.size()) == s.numPieces) {
            for (int i = 0; i < s.numPieces; ++i)
                if (st.pieces[lt::piece_index_t(i)] && !t.unwritten.count(i))
                    s.have.setBit(i);
        }
        // right after the add libtorrent names no piece until it has looked at the resume data: the pieces that data
        // names, as before the add (a download was shown at 0 % for a moment after a start on a busy machine). A copy of
        // its own: the pieces of `replayed` go one by one as libtorrent names them. Its size is rounded up to whole bytes
        const bool resumeLook = st.state == lt::torrent_status::checking_resume_data && int(t.restoredHave.size()) >= s.numPieces
                                && s.have.count(true) == 0;
        if (st.state != lt::torrent_status::checking_resume_data && !t.restoredHave.empty())
            t.restoredHave.clear();   // libtorrent names them itself from now on
        if (resumeLook)
            for (int i = 0; i < s.numPieces; ++i)
                if (t.restoredHave[std::size_t(i)])
                    s.have.setBit(i);
        // [ui-i] what arrives now (nothing while paused or offline)
        if (t.downloading.size() == s.numPieces && m_online && !(flags & lt::torrent_flags::paused))
            s.downloading = t.downloading;
        if (withFiles) {
            std::vector<std::int64_t> fp;
            if (t.inSession)
                t.h.file_progress(fp, lt::torrent_handle::piece_granularity);
            if (t.filePrio.empty() && t.inSession)
                t.filePrio = t.h.get_file_priorities();
            // [iss-12] held until its names are decided: the priorities it gets then
            const std::vector<lt::download_priority_t> held = t.namesHeld ? wantedPriorities(t) : std::vector<lt::download_priority_t>();
            const std::vector<lt::download_priority_t> &prio = t.namesHeld ? held : t.filePrio;
            const lt::file_storage &fs = ti.layout();
            for (int i = 0; i < fs.num_files(); ++i) {
                const lt::file_index_t fi(i);
                TorrentFile f;
                f.path = qs(programPath(fs, fi));   // [small-611] a pad file in a ".pad" folder (bt_pad.h)
                f.size = fs.file_size(fi);
                f.offset = fs.file_offset(fi);
                f.priority = fs.pad_file_at(fi) ? 0
                             : (std::size_t(i) < prio.size() ? int(static_cast<std::uint8_t>(prio[std::size_t(i)])) : 4);
                f.done = resumeLook ? doneByPieces(s, ti, f) : std::size_t(i) < fp.size() ? fp[std::size_t(i)] : 0;
                if (f.priority > 0) {
                    s.totalSize += f.size;
                    s.totalDone += f.done;
                }
                s.files.append(f);
            }
        }
        swapMask(t, s);   // [frag-611]
    }
    noteNames(t, s);   // [iss-12]
    const bool userPaused = (flags & lt::torrent_flags::paused) && !(flags & lt::torrent_flags::auto_managed);
    const bool queued = (flags & lt::torrent_flags::paused) && (flags & lt::torrent_flags::auto_managed);
    s.paused = userPaused;
    s.finished = reallyFinished(t);
    s.filesMissing = t.uploadHold && t.notWhole;   // [btaway-618] round 6
    s.filesChangedKept = !t.rec.changedKept.isEmpty() && !t.checkAsked;   // round 8c (a check asked for: the engine's check decides)
    // [iss-5] why a finished torrent does not seed (the user's pause first: it holds whatever else changes)
    s.seedPaused = s.finished && t.rec.seedPaused;
    if (s.finished && userPaused && !t.rec.seedPaused && t.rec.seededPath.isEmpty())
        s.notSeeding = t.rec.notShared ? (offByFolder(m_unsharedFile.value(t.id))   // [net-611] G4
                                          //: Transfers and Published, BitTorrent: why a finished torrent does not seed
                                          //: (after "not seeding: "): a file of it lies in a folder of Shared Files whose
                                          //: BitTorrent is switched off (right click on the folder, Networks)
                                          ? MX_TR("its folder is switched off for BitTorrent in Shared Files")
                                          : MX_TR("no longer shared"))
                       : t.rec.seedLimitReached ? seedLimitReachedText()   // [iss-47] the engine offers Resume for it
                       : !m_cfg.seedCompleted ? MX_TR("seeding of finished torrents is off (Settings, Torrent Seeding)")
                                              : QString();
    // a paused torrent gets no further status updates: do not keep showing its last rate
    const bool moving = m_online && !(flags & lt::torrent_flags::paused);
    s.rateDownBps = moving ? st.download_payload_rate : 0;
    s.rateUpBps = moving ? st.upload_payload_rate : 0;
    s.uploadedBytes = qMax<qint64>(st.all_time_upload, t.uploadedAtStart);   // [ui-l] no status yet: what the resume data says
    s.seededPath = t.rec.seededPath;
    s.seededMtimeMs = t.rec.seededMtimeMs;   // [seedkeep-617]
    s.noRow = t.rec.noRow || m_rowlessPending.contains(t.id);   // [seed-611] also while its note is being written
    s.isPrivate = t.ti && t.ti->priv();
    s.unsharedFile = m_unsharedFile.value(t.id);
    s.uploadedSession = s.uploadedBytes - t.uploadedAtStart;
    s.seeds = st.num_seeds;
    s.peers = qMax(0, st.num_peers - st.num_seeds);
    s.seedsTotal = st.num_complete;
    s.peersTotal = st.num_incomplete;
    s.sources = t.sources;
    s.channels = t.channels;   // [engine-4]
    if (t.naming == -1)
        s.errorText = t.namingError;   // [iss-12] why it waits (retryNames())
    if (st.errc && !t.partPadding) {   // [part-612] not while it is repaired
        s.errorText = qs(st.errc.message());
        if (t.partPadTries >= 3 && st.errc == lt::errors::file_too_short)   // [part-612] repaired 3 times: why it waits
            s.errorText = partPadText(t, s.errorText);
        s.state = TransferState::Error;
        s.statusText = MX_TR("Error: %1").arg(maybeProgramText(s.errorText));
        return s;
    }
    const int pct = s.totalSize > 0 ? int(s.totalDone * 100 / s.totalSize) : int(st.progress_ppm / 10000);
    if (isChecking(st.state)) {
        s.state = TransferState::Verifying;
        s.statusText = MX_TR("Checking %1%").arg(int(st.progress_ppm / 10000));
    } else if (userPaused) {
        s.state = s.finished ? TransferState::Completed : TransferState::Paused;
        s.statusText = s.finished ? (t.rec.seedPaused ? MX_TR("Completed, paused")
                                     : !s.notSeeding.isEmpty() ? MX_TR("Completed, not seeding: %1").arg(programText(s.notSeeding))
                                                               : MX_TR("Completed"))
                                  : MX_TR("Paused (%1%)").arg(pct);
    } else if (queued) {
        s.state = s.finished ? TransferState::Completed : TransferState::Queued;
        s.statusText = s.finished ? MX_TR("Completed (queued for seeding)") : MX_TR("Locally Queued");
    } else if (!m_online) {
        s.state = s.finished ? TransferState::Completed : TransferState::Queued;
        s.statusText = MX_TR("Offline");
    } else if (s.finished) {
        s.state = TransferState::Seeding;
        s.statusText = st.num_peers > 0 ? MX_TR("Seeding to %1").arg(countNoun(st.num_peers, MX_TR("peer"))) : MX_TR("Seeding");
    } else if (st.state == lt::torrent_status::downloading_metadata) {
        s.state = TransferState::FindingSources;
        s.statusText = MX_TR("Fetching metadata (%1)").arg(countNoun(st.num_peers, MX_TR("peer")));
    } else if (st.is_finished && !t.reserved.empty()) {
        s.state = TransferState::Transferring;
        s.statusText = MX_TR("%1%, waiting for %2 from other networks").arg(pct).arg(countNoun(t.reserved.size(), MX_TR("piece")));
    } else if (st.download_payload_rate > 0) {
        s.state = TransferState::Transferring;
        s.statusText = MX_TR("Downloading %1% from %2 (%3)").arg(pct).arg(countNoun(st.num_peers, MX_TR("peer")), countNoun(st.num_seeds, MX_TR("seed")));
    } else if (st.num_peers > 0) {
        s.state = TransferState::Connecting;
        s.statusText = MX_TR("%1%, connected to %2").arg(pct).arg(countNoun(st.num_peers, MX_TR("peer")));
    } else {
        s.state = TransferState::FindingSources;
        s.statusText = MX_TR("%1%, looking for peers").arg(pct);
    }
    return s;
}

void Worker::updateStatus()
{
    NetworkStatus ns;
    ns.net = Net::BitTorrent;
    int active = 0;
    bool anyPeer = false;
    for (const auto &kv : m_t) {
        if (kv.second.removing)
            continue;
        ++active;
        if (kv.second.haveStatus && kv.second.st.num_peers > 0)
            anyPeer = true;
    }
    active += int(m_libPendingIds.size());   // [iss-9] they are the user's torrents too, only not added yet
    if (!m_online) {
        ns.state = ConnState::Disconnected;
        ns.statusText = MX_TT("Offline, %1").arg(typedNoun(active, MX_TR("torrent")));
    } else {
        const bool up = (!m_listen.isEmpty() && (!m_cfg.dht || m_dhtNodes > 0)) || anyPeer;
        ns.state = up ? ConnState::Connected : ConnState::Connecting;
        if (m_cfg.dht)
            ns.statusText = MX_TT("DHT: %1, %2").arg(typedNoun(m_dhtNodes, MX_TR("node"))).arg(typedNoun(active, MX_TR("torrent")));
        else
            ns.statusText = MX_TT("DHT off, %1").arg(typedNoun(active, MX_TR("torrent")));
        if (m_listen.isEmpty())   // [lang-1] review 2: whole texts, the part before a text of ours
            ns.statusText = MX_TT("%1, not listening").arg(ns.statusText.toTyped());
    }
    if (m_libTotal > 0)   // [iss-9] the shared files of the last session are being added
        ns.statusText = MX_TT("%1, adding shared files (%2 of %3)").arg(ns.statusText.toTyped()).num(m_libDone).num(m_libTotal);
    ns.peers = m_dhtNodes;
    ns.firewalled = !m_incoming;
    ns.listenPort = m_listenPort;
    ns.externalAddress = m_externalIp;
    ns.rateDownBps = m_rateDown;
    ns.rateUpBps = m_rateUp;
    post([sink = m_sink, ns, n = m_dhtNodes] { sink->wStatus(ns, n); });
    // [iss-47] round 3: what the DHT did, for the Connection Test and the local API
    DhtCounts dc;
    if (m_ses && m_cfg.dht) {
        dc.messagesIn = m_dhtMsgIn;
        dc.queriesDropped = m_dhtDropped;
        dc.bytesIn = m_dhtBytesIn;
        dc.bytesOut = m_dhtBytesOut;
        dc.sendBudgetBps = m_dhtBudgetBps > 0 ? m_dhtBudgetBps : 8000;   // 8,000: libtorrent's default
        dc.librarySeeds = int(m_libDht.size());
        dc.libraryGapMs = int(libDhtGapMs());
    }
    post([sink = m_sink, dc] { sink->wDhtCounts(dc); });
}


// ------------------------------------------------------------------------------------------------ [diag-1] connection test
namespace {
// "timed out" / "refused" / "handshake" / "banned" / "" (not a failure: a normal disconnect)
QString failureKind(const lt::error_code &e, lt::operation_t op)
{
    namespace le = lt::errors;
    if (e.category() == lt::libtorrent_category()) {
        switch (e.value()) {
        case le::timed_out_no_handshake:
        case le::no_incoming_encrypted:
        case le::no_rc4_mode:
        case le::invalid_info_hash:
        case le::sync_hash_not_found:
        case le::invalid_encryption_constant:
        case le::unsupported_encryption_mode:
        case le::unsupported_encryption_mode_selected:
            return QStringLiteral("handshake");
        case le::peer_banned:
        case le::self_connection:
        case le::banned_by_ip_filter:
            return QStringLiteral("banned");
        case le::timed_out:
            return op == lt::operation_t::connect ? QStringLiteral("timed out") : QString();
        default:
            break;
        }
    }
    if (op != lt::operation_t::connect) return QString();
    if (e == boost::asio::error::timed_out || e == boost::asio::error::host_unreachable || e == boost::asio::error::network_unreachable)
        return QStringLiteral("timed out");
    if (e == boost::asio::error::connection_refused || e == boost::asio::error::connection_reset)
        return QStringLiteral("refused");
    return QStringLiteral("other");
}
} // namespace

void Worker::diagAlert(lt::alert *a)
{
    const qint64 now = m_clock.elapsed();
    switch (a->type()) {
    case lt::peer_connect_alert::alert_type: {
        auto *pa = static_cast<lt::peer_connect_alert *>(a);
        Torrent *t = find(pa->handle);
        if (pa->direction == lt::peer_connect_alert::direction_t::out) {
            ++m_connectOk;
            if (t) {
                ++t->diag.connectAttempts;
                ++t->rec.trace.outgoing;   // [iss-47]
                noteTrace(*t);
            }
        } else if (t) {
            ++t->diag.fromIncoming;
            const qint64 epoch = QDateTime::currentMSecsSinceEpoch();   // [iss-47]
            ++t->rec.trace.incoming;
            if (t->rec.trace.firstIncomingMs == 0) t->rec.trace.firstIncomingMs = epoch;
            t->rec.trace.lastIncomingMs = epoch;
            noteTrace(*t);
        }
        break;
    }
    case lt::peer_disconnected_alert::alert_type:
    case lt::peer_error_alert::alert_type: {
        auto *pa = static_cast<lt::peer_alert *>(a);
        lt::error_code ec;
        lt::operation_t op;
        if (a->type() == lt::peer_disconnected_alert::alert_type) {
            auto *d = static_cast<lt::peer_disconnected_alert *>(a);
            ec = d->error;
            op = d->op;
        } else {
            auto *d = static_cast<lt::peer_error_alert *>(a);
            ec = d->error;
            op = d->op;
        }
        const QString kind = failureKind(ec, op);
        if (kind.isEmpty()) break;
        ++m_connectFailed;
        Torrent *t = find(pa->handle);
        if (!t) break;
        // a failed outgoing attempt is an attempt too (peer_connect_alert only reports successes)
        if (kind != QLatin1String("banned") || op == lt::operation_t::connect) ++t->diag.connectAttempts;
        if (kind == QLatin1String("timed out")) ++t->diag.failedTimeout;
        else if (kind == QLatin1String("refused")) ++t->diag.failedRefused;
        else if (kind == QLatin1String("handshake")) ++t->diag.failedHandshake;
        else if (kind == QLatin1String("banned")) ++t->diag.failedBanned;
        else ++t->diag.failedOther;
        break;
    }
    case lt::incoming_connection_alert::alert_type: {
        auto *ia = static_cast<lt::incoming_connection_alert *>(a);
        // TCP and uTP apart: only a TCP connection proves the TCP port is open
        if (ia->socket_type == lt::socket_type_t::utp || ia->socket_type == lt::socket_type_t::utp_ssl) m_incomingUtpMs.push_back(now);
        else m_incomingMs.push_back(now);
        break;
    }
    case lt::dht_reply_alert::alert_type: {
        auto *da = static_cast<lt::dht_reply_alert *>(a);
        if (Torrent *t = find(da->handle)) {
            ++t->diag.dhtLookups;
            t->diag.dhtPeers += da->num_peers;
            t->diag.fromDht += da->num_peers;
            // [iss-47] the port it was announced with: libtorrent's announce_port, else implied (the DHT takes the
            // packet's source port) while incoming uTP is on (torrent::dht_announce()), else the listen port
            const lt::settings_pack pack = currentPack();
            const int ap = pack.get_int(lt::settings_pack::announce_port);
            t->rec.trace.dhtReplyMs = QDateTime::currentMSecsSinceEpoch();
            t->rec.trace.dhtReplyPeers = da->num_peers;
            t->rec.trace.announcedPort = ap > 0 ? ap : pack.get_bool(lt::settings_pack::enable_incoming_utp) ? 0 : m_listenPort;
            noteTrace(*t);
            qCDebug(lcBt) << "torrent" << t->id.left(8) << "announced on the DHT:" << da->num_peers << "peers in the answer, port"
                          << t->rec.trace.announcedPort;
        }
        break;
    }
    case lt::tracker_reply_alert::alert_type: {
        auto *ta = static_cast<lt::tracker_reply_alert *>(a);
        if (Torrent *t = find(ta->handle)) {
            TrackerDiag &td = t->trk[qs(ta->tracker_url())];
            td.contacted = true;
            td.dnsFailed = false;
            td.error.clear();
            td.peersReturned = ta->num_peers;
            t->diag.fromTrackers += ta->num_peers;
            t->rec.trace.trackerOkMs = QDateTime::currentMSecsSinceEpoch();   // [iss-47]
            noteTrace(*t);
            pauseWaited(*t, false);   // [seed-611]
        }
        break;
    }
    case lt::tracker_error_alert::alert_type: {
        auto *ta = static_cast<lt::tracker_error_alert *>(a);
        if (Torrent *t = find(ta->handle)) {
            TrackerDiag &td = t->trk[qs(ta->tracker_url())];
            td.contacted = true;
            const lt::error_code &e = ta->error;
            td.dnsFailed = e == boost::asio::error::host_not_found || e == boost::asio::error::host_not_found_try_again
                           || e == boost::asio::error::no_data || e == boost::asio::error::no_recovery
                           || qs(e.message()).contains(QLatin1String("resolve"), Qt::CaseInsensitive)
                           || qs(e.message()).contains(QLatin1String("host not found"), Qt::CaseInsensitive);
            const QString reason = qs(ta->failure_reason());
            td.error = (td.dnsFailed ? MX_TR("name does not resolve: ") : QString()) + (reason.isEmpty() ? qs(e.message()) : reason);
            t->rec.trace.trackerErrorMs = QDateTime::currentMSecsSinceEpoch();   // [iss-47] its words, not its address
            t->rec.trace.trackerError = td.error.left(300);
            noteTrace(*t);
            pauseWaited(*t, false);   // [seed-611]
        }
        break;
    }
    case lt::portmap_alert::alert_type: {
        auto *pa = static_cast<lt::portmap_alert *>(a);
        PortMapping m;
        m.net = Net::BitTorrent;
        m.proto = pa->map_protocol == lt::portmap_protocol::udp ? QStringLiteral("UDP") : QStringLiteral("TCP");
        m.internalPort = m_listenPort;
        m.externalPort = pa->external_port;
        m.method = pa->map_transport == lt::portmap_transport::upnp ? QStringLiteral("UPnP") : QStringLiteral("NAT-PMP");
        m.result = PortMapping::Mapped;
        m.when = QDateTime::currentDateTime();
        m_ownMaps.insert(QStringLiteral("%1/%2/%3").arg(m.proto).arg(static_cast<int>(pa->mapping)).arg(m.method), m);
        break;
    }
    case lt::portmap_error_alert::alert_type: {
        auto *pa = static_cast<lt::portmap_error_alert *>(a);
        if (!m_online) break;   // removal while going offline: not a mapping failure
        PortMapping m;
        m.net = Net::BitTorrent;
        m.proto = QStringLiteral("TCP/UDP");
        m.internalPort = m_listenPort;
        m.method = pa->map_transport == lt::portmap_transport::upnp ? QStringLiteral("UPnP") : QStringLiteral("NAT-PMP");
        m.result = PortMapping::Failed;
        m.error = mx::TypedText::either(qs(pa->error.message()));   // [lang-1] libtorrent's text: ours only when one of our texts whole
        m.when = QDateTime::currentDateTime();
        m_ownMaps.insert(QStringLiteral("err/%1/%2").arg(static_cast<int>(pa->mapping)).arg(m.method), m);
        break;
    }
    default:
        break;
    }
}

void Worker::postDiag()
{
    const qint64 now = m_clock.elapsed();
    auto prune = [now](std::vector<qint64> &v) {
        v.erase(std::remove_if(v.begin(), v.end(), [now](qint64 t) { return now - t > 15 * 60 * 1000; }), v.end());
    };
    prune(m_incomingMs);
    prune(m_incomingUtpMs);
    QHash<QString, TorrentDiag> out;
    bool anyActive = false;
    int encPeers = 0, plainPeers = 0, utpPeers = 0;   // [enc-1]
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (t.removing || !t.haveStatus) continue;
        TorrentDiag d = t.diag;
        d.valid = true;
        d.hasMetadata = t.st.has_metadata;
        const bool paused = (t.st.flags & lt::torrent_flags::paused) != lt::torrent_flags_t{};
        const bool autoManaged = (t.st.flags & lt::torrent_flags::auto_managed) != lt::torrent_flags_t{};
        d.queued = paused && autoManaged && !t.st.is_finished && m_online;
        d.paused = paused && !d.queued;
        d.activeSec = std::chrono::duration_cast<std::chrono::seconds>(t.st.active_duration).count();
        d.knownPeers = t.st.list_peers;
        d.knownSeeds = t.st.list_seeds;
        d.downBps = t.st.download_payload_rate;
        d.dhtNodes = m_cfg.dht ? m_dhtNodes : -1;
        d.dhtEnabled = m_cfg.dht && m_online;
        if (t.st.num_peers == 0) d.connectedNow = d.seedsConnected = d.chokingUs = d.interesting = d.slowPeers = 0;
        if (t.st.num_peers > 0) { encPeers += t.encPeers; plainPeers += t.plainPeers; utpPeers += t.utpPeers; }
        if (!paused && !t.st.is_finished) anyActive = true;
        out.insert(t.id, d);
    }
    PluginDiagnostics s;
    s.valid = true;
    if (m_online) {
        const int port = m_listenPort > 0 ? m_listenPort : m_port;
        PortBinding tcp, udp;
        tcp.proto = QStringLiteral("TCP");
        udp.proto = QStringLiteral("UDP");
        tcp.port = udp.port = port;
        tcp.purpose = QStringLiteral("peers");
        udp.purpose = m_cfg.utp ? MX_TR("DHT and uTP peers") : QStringLiteral("DHT");
        tcp.ok = udp.ok = !m_listen.isEmpty();
        if (m_listen.isEmpty()) {
            tcp.error = udp.error = m_listenError.isEmpty() ? MX_TT("not listening yet") : TypedText::either(m_listenError);   // libtorrent's words
            if (m_listenErrorPort > 0) tcp.port = udp.port = m_listenErrorPort;
        }
        tcp.mapByCore = udp.mapByCore = m_cfg.coreMapsPorts;
        s.bindings << tcp;
        if (m_cfg.dht || m_cfg.utp) s.bindings << udp;
    }
    if (!m_cfg.coreMapsPorts) s.ownMappings = m_ownMaps.values();
    const int in15 = int(m_incomingMs.size());
    s.incomingConnections = in15 + int(m_incomingUtpMs.size());
    if (in15 > 0) {
        s.tcpIn = Reach::Yes;
        s.tcpEvidence = MX_TT("%1 in the last 15 min").arg(typedNoun(in15, MX_TR("incoming TCP peer connection")));
    } else if (m_online && anyActive && m_clock.elapsed() > 15 * 60 * 1000 && m_connectOk > 20) {
        s.tcpIn = Reach::No;
        s.tcpEvidence = MX_TT("no incoming peer connection in 15 min while downloading");
    }
    if (!m_incomingUtpMs.empty()) {
        s.udpIn = Reach::Yes;
        s.udpEvidence = MX_TT("%1 in the last 15 min").arg(typedNoun(qint64(m_incomingUtpMs.size()), MX_TR("incoming uTP connection")));
    } else if (m_cfg.dht && m_dhtNodes > 50 && m_dhtMsgIn > 0) {
        s.udpEvidence = MX_TT("DHT answers arrive (outgoing UDP works); no incoming uTP connection yet");
    }
    s.externalAddress = m_externalIp;
    s.externalSeenBy = MX_TT("BitTorrent peers and trackers");
    s.dhtNodes = m_cfg.dht && m_online ? m_dhtNodes : -1;
    s.dhtReplies = m_idxDhtMsgIn >= 0 ? int(qMin<qint64>(m_dhtMsgIn, INT_MAX)) : -1;
    s.connectAttempts = m_connectOk + m_connectFailed;
    s.connectOk = m_connectOk;
    if (m_cfg.announcePort > 0 && m_cfg.announcePort != m_listenPort)
        s.items << DiagItem{QStringLiteral("bitTorrent.announce"), MX_TT("Announced port"), DiagLevel::Ok,
                            TypedText::outside(QString::number(m_cfg.announcePort)), MX_TT("the router's external port for %1").num(m_listenPort), ShownText()};
    // [iss-47] round 3: queries of other DHT nodes that went without an answer (libtorrent's send budget was spent).
    // Shown only when there are any
    if (m_cfg.dht && m_online && m_dhtDropped > 0) {
        DiagItem d;
        d.id = QStringLiteral("bitTorrent.dhtDropped");
        d.check = /*: Connection Test, BitTorrent group: the name of a row. The DHT is the part of BitTorrent that finds peers
                     without a tracker; other computers ask this one there and should get an answer */
            MX_TT("DHT questions not answered");
        d.level = DiagLevel::Limited;
        d.result = /*: Connection Test, BitTorrent, "DHT questions not answered": %n questions of other DHT nodes went
                      without an answer since BitTorrent started */
            MX_TN("%n not answered", "%n not answered", qMin<qint64>(m_dhtDropped, INT_MAX));
        d.details = /*: Connection Test, BitTorrent, "DHT questions not answered", details. %n: every DHT message that came
                       in since BitTorrent started (answers to this computer and questions of others) */
            MX_TN("of %n DHT message received", "of %n DHT messages received", qMin<qint64>(m_dhtMsgIn, INT_MAX));
        d.explain = /*: Connection Test, BitTorrent, "DHT questions not answered", the explanation. "Also seed shared library
                       files as torrents" is the name of a setting (Settings, BitTorrent): keep it as translated there */
            MX_TT("Other computers of the DHT asked this one and got no answer, because what BitTorrent may send on the DHT "
                  "was used up. A computer that gets no answer forgets this one, and your torrents are found less often. A "
                  "few now and then do no harm. If the number keeps growing, turn off \"Also seed shared library files as "
                  "torrents\" or share fewer files, and tell us in a bug report.");
        s.items << d;
    }
    {   // [enc-1] protocol encryption (MSE / PE) of the connected peers
        DiagItem e;
        e.id = QStringLiteral("bitTorrent.encryption");
        e.check = MX_TT("Encryption");
        const int all = encPeers + plainPeers;
        const TypedText mode = m_cfg.encryption == QLatin1String("forced") ? MX_TT("required")
                               : m_cfg.encryption == QLatin1String("disabled") ? MX_TT("disabled") : MX_TT("preferred");
        if (m_cfg.encryption == QLatin1String("disabled")) {
            e.level = DiagLevel::Off;
            e.result = MX_TT("Off");
        } else {
            e.level = all > 0 ? DiagLevel::Ok : DiagLevel::Unknown;
            e.result = all > 0 ? /*: Connection Test, BitTorrent, Encryption. %n: connected peers whose connection is encrypted; %1: all connected peers ("12 peers") */ MX_TN("%n of %1 encrypted", "%n of %1 encrypted", encPeers).arg(typedNoun(all, MX_TR("peer"))) : MX_TT("No peers connected");
        }
        e.details = all > 0 ? MX_TT("protocol encryption %1, %2 over uTP").arg(mode).num(utpPeers)
                            : MX_TT("protocol encryption %1").arg(mode);
        e.explain = MX_TT("BitTorrent protocol encryption (MSE) hides the content of peer connections from simple filtering "
                                   "by a provider. It does not hide your IP address from the peers and it is not anonymity. "
                                   "Trackers and DHT are not encrypted.");
        s.items << e;
    }
    post([sink = m_sink, out, s] { sink->wDiag(out, s); });
}

} // namespace bt
} // namespace mx
