// [ghost-618] issue 73: no file data for a torrent without a row in Transfers.
//
// The core says the rows will be told (TorrentBackend::expectRows, RealCore before the plugins' start); from then on:
// - at its add (sessionAdd, every way into libtorrent: a restored record, the engine's add, a drop's or a rename's add
//   again) a torrent that no rows tell names starts upload only: it asks no peer for a piece. A torrent without a row
//   kept seeding (Record::noRow) and a seed of a library file are upload only by their own add: not held here
// - the engine tells the rows at its start (reconcileTorrents) and within a second of every change (its tick,
//   tellRowsIfChanged): a tell that names a held torrent lets it go (Worker::torrentsWithRows)
// - a torrent no tell names is judged without a row once the tells have settled (none for a second) after its add, or
//   30 s after its add with no tell since: it stays upload only (paused when it is not complete, not auto-managed), and
//   it is said (mx/data_guard.h: one line an item, at most one every 10 minutes). Only a tell judges: while no tell has
//   come at all (m_rowsKnown false) nothing is paused and no flag is changed; it stays upload only (nothing is fetched)
//   and one line says that the list has said nothing yet (r2)
// - a tell that names a held torrent gives back what it was: upload mode, auto-managed and paused as before the hold
//   (one the user paused stays paused, a queued one stays queued)
// - a session made in the middle of a run (the session of the torrents only over I2P) has the last tell from its start
//   (BtPlugin keeps it, Worker::setRowsAtStart)
// - the WATCH (guardWatch, at each status of the torrent): libtorrent's payload download counter of a torrent that may
//   not fetch rises: held at once and said. The add and the tells above leave nothing to it: it fires only for a cause
//   nobody knows (a flag lost on a path not looked at, libtorrent leaving upload mode by itself)
// - a stream's torrent that fetches only the pieces the engine names (streamOn and streamRestrict: while a player reads)
//   is not held by the watch. The engine's list holds a stream's download while its stream lives: its tell names it
// Nothing is deleted: the torrent stays, its files stay. Without expectRows (a backend no engine tells: the tests of the
// plugin alone) only the torrents without a row and the seeds of library files are watched.

#include "bt_common.h"
#include "bt_worker.h"
#include "mx/data_guard.h"

#include <QtCore/QDir>

#include <libtorrent/session.hpp>

#include <utility>

namespace mx {
namespace bt {

namespace {
constexpr qint64 kNoWordMs = 30000;    // a torrent no tell could judge within this after its add: no row
constexpr qint64 kSettledMs = 1000;    // the tells settled: none for this long (a start's tell and its rows given back)
} // namespace

bool Worker::guardExempt(const Torrent &t) const
{
    // upload only by their own add (and watched), or leaving
    return t.rec.noRow || !t.rec.seededPath.isEmpty() || t.removing || t.leavingOnly || m_rowlessPending.contains(t.id)
           || (t.rec.afterRename & Record::kAfterRemove)   // r2 its removal waits for a step (a rename, a drop): it leaves
           || t.leavingSoon;   // r4 or for the note of its files (BtPlugin::removeTorrent): it leaves, expected
}

// r6 told at the click (BtPlugin::removeTorrent, at once: not behind the commands that wait, nor the removal's own way):
// it leaves, expected; the guard never judges it (no "blocked" line, nothing in the report). stop (not a move to the
// other session): nothing more is fetched for it from now on: upload only (no new request), not auto-managed (libtorrent
// would take it out of upload mode and resume it) and paused (the blocks its peers still owe it are not sent: a queue of
// requests is seconds of data). The pause the removal makes first anyway (takeLeftWord: "paused first, so no peer sends
// it a block any more"), only earlier; the word of its files is still taken by the removal after its pause, as before,
// and counts what is on the disk then
void Worker::leavingSoon(const QString &id, quint64 gen, bool stop)
{
    Torrent *t = find(id);
    if (!t || (gen != kAnyAdd && t->gen != gen) || t->removing || t->leavingSoon)   // (as removeTorrent takes it: not an add that follows)
        return;
    t->leavingSoon = true;
    if (!stop)
        return;
    const bool fetching = t->inSession && t->h.is_valid() && t->haveStatus && !t->st.is_finished && !t->st.is_seeding
                          && !(t->st.flags & lt::torrent_flags::paused) && !(t->st.flags & lt::torrent_flags::upload_mode);
    if (t->inSession && t->h.is_valid()) {
        t->h.unset_flags(lt::torrent_flags::auto_managed);
        t->h.set_flags(lt::torrent_flags::upload_mode);
        t->h.pause();
    } else if (t->later) {
        t->later->flags = (t->later->flags | lt::torrent_flags::upload_mode) & ~lt::torrent_flags::auto_managed;
    }
    if (fetching)
        qCInfo(lcBt) << "torrent" << t->id.left(8) << "is being removed: nothing more is fetched for it";
}

void Worker::guardAtAdd(Torrent &t, lt::add_torrent_params &atp)
{
    if (!m_expectRows || guardExempt(t))
        return;
    t.guard.seq = m_rowTellSeq;
    t.guard.sinceMs = m_clock.elapsed();
    if (m_rowsKnown && m_rowIds.contains(t.id) && !t.guard.held)
        return;   // its row is known (an add again: a drop's, a rename's)
    if (!t.guard.held) {
        t.guard.judged = false;
        // r5 an upload hold of the finished-torrent rule (Torrent::uploadHold, also a damaged record's: holdUntilRow) is
        // not the guard's to give back: its own end (endUploadHold) lifts it
        t.guard.upBefore = bool(atp.flags & lt::torrent_flags::upload_mode) && !t.uploadHold;
    }
    t.guard.held = true;
    atp.flags |= lt::torrent_flags::upload_mode;
}

void Worker::setRowsAtStart(const QStringList &ids)
{
    m_rowIds = QSet<QString>(ids.cbegin(), ids.cend());
    m_rowsKnown = true;
    m_rowTellSeq = 1;
    m_rowTellMs = 0;   // (m_clock starts in init())
}

quint64 Worker::flagsForTests(const QString &id) const
{
    lt::session *ses = m_sesMain.load();
    const QByteArray h = QByteArray::fromHex(id.toLatin1());
    if (!ses || h.size() != 20)
        return 0;
    try {
        const lt::torrent_handle th = ses->find_torrent(lt::sha1_hash(h.constData()));
        return th.is_valid() ? static_cast<std::uint64_t>(th.flags()) : 0;
    } catch (const std::exception &) {   // the torrent went away meanwhile
        return 0;
    }
}

void Worker::guardHold(Torrent &t, const QString &cameNote, qint64 bytes)
{
    const bool complete = t.haveStatus && (t.st.is_finished || t.st.is_seeding);
    if (t.inSession && t.h.is_valid()) {
        if (!t.guard.judged) {   // what the release gives back
            const lt::torrent_flags_t f = t.h.flags();   // r2 at this moment (a status may be stale, or not come yet)
            if (!t.guard.held)   // (held at its add: guardAtAdd noted it)
                t.guard.upBefore = bool(f & lt::torrent_flags::upload_mode) && !t.uploadHold;
            t.guard.autoManaged = t.guard.autoManaged || bool(f & lt::torrent_flags::auto_managed);   // (or put off: setAutoManaged)
            // paused by the guard: resumed by the release. r5 not one held upload-only already (uploadHold: a finished
            // one, one restored from a damaged record): it seeds what it has and fetches nothing
            t.guard.paused = !complete && !(f & lt::torrent_flags::paused) && !t.uploadHold;
        }
        // not auto-managed: libtorrent takes an auto-managed torrent out of upload mode by itself
        t.h.unset_flags(lt::torrent_flags::auto_managed);
        t.h.set_flags(lt::torrent_flags::upload_mode);
        if (t.guard.paused)
            t.h.pause();
    } else if (t.later) {
        if (!t.guard.judged) {
            if (!t.guard.held)
                t.guard.upBefore = bool(t.later->flags & lt::torrent_flags::upload_mode) && !t.uploadHold;
            t.guard.autoManaged = bool(t.later->flags & lt::torrent_flags::auto_managed);
        }
        t.later->flags = (t.later->flags | lt::torrent_flags::upload_mode) & ~lt::torrent_flags::auto_managed;
    }
    t.guard.held = t.guard.judged = true;
    t.guard.heldMs = m_clock.elapsed();
    const QString save = !t.st.save_path.empty() ? QString::fromStdString(t.st.save_path) : t.rec.savePath;
    const bool streams = inStreamCache(save);
    // r2 a "blocked" line is only for data that tried to arrive, or a torrent that would have fetched for something no
    // row names and no known state explains. A stream's torrent of an earlier run held at nothing by the stream folder's
    // rule is a known state (the start's audit counts it): held, not said
    if (bytes <= 0 && (t.streamByCache || (streams && t.streamOn && t.streamRestrict)))
        return;
    if (bytes <= 0 && t.uploadHold && t.holdUntilRow) {   // r5 a known state (expected): restored from a damaged record, upload only by that
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "restored from a damaged record, no row names it: it seeds what it has, nothing is fetched";
        return;
    }
    dataguard::Block b;
    b.network = m_guardNet;
    b.kind = t.rec.noRow                    ? QStringLiteral("torrent without a row (kept seed)")
             : !t.rec.seededPath.isEmpty() ? QStringLiteral("torrent without a row (library seed)")
             : streams                     ? QStringLiteral("torrent without a row (stream leftover)")
             : t.gen == 0                  ? QStringLiteral("torrent without a row (record of an earlier run)")
                                           : QStringLiteral("torrent without a row (added this run)");
    b.id = t.id;
    b.origin = (t.gen == 0 ? QStringLiteral("restored at start from its record") : QStringLiteral("added this run")) + cameNote;
    b.bytes = bytes;
    b.action = t.guard.paused ? QStringLiteral("paused, its files kept") : QStringLiteral("upload only now, its files kept");
    b.state = QStringLiteral("rowless note ") + (m_rowStamps.contains(t.id) ? QStringLiteral("yes") : QStringLiteral("no"))
              + QStringLiteral(", complete ") + (complete ? QStringLiteral("yes") : QStringLiteral("no")) + QStringLiteral(", folder: ")
              + (streams ? QStringLiteral("under Streams") : QStringLiteral("not of streams"));
    dataguard::blocked(b);
}

// r5 libtorrent's upload_mode of one torrent has two owners here: the guard's hold (what it was before: upBefore) and the
// finished-torrent rule's (Torrent::uploadHold, also a damaged record's: holdUntilRow; ended by Worker::endUploadHold,
// the one way out letFetch). The one place that says whether it may be lifted, for both: only when neither holds it (the
// guard's own hold is asked as it ends: guardRelease; the rule's at its end: endUploadHold asks guardHoldsUploadOnly)
bool Worker::uploadOnlyFree(const Torrent &t) const
{
    return !t.uploadHold && !t.guard.upBefore;
}

bool Worker::guardHoldsUploadOnly(const Torrent &t) const
{
    return m_expectRows && t.guard.held && !guardExempt(t);
}

void Worker::guardRelease(Torrent &t)
{
    if (!(t.inSession && t.h.is_valid()) && !t.later)
        return;   // r2 on its way into libtorrent (its add alert not come): guardJudge lets it go once it is there
    const bool wasJudged = t.guard.judged;
    // what it was before the hold, exactly: upload mode, auto-managed (a queued one is queued again), paused (only a
    // pause of the guard is undone: one the user paused stays paused)
    if (t.inSession && t.h.is_valid() && t.unsureHold) {
        // r3 held for the shared list as well (holdUnsure, paused): that hold's end gives these back, not this one
        if (uploadOnlyFree(t))   // r5
            t.h.unset_flags(lt::torrent_flags::upload_mode);
        t.unsureAuto = t.unsureAuto || t.guard.autoManaged;
        t.unsureRan = t.unsureRan || (wasJudged && t.guard.paused);
    } else if (t.inSession && t.h.is_valid()) {
        if (uploadOnlyFree(t))   // r5
            t.h.unset_flags(lt::torrent_flags::upload_mode);
        if (t.guard.autoManaged && t.uploadHold)   // [btaway-618] round 8: never auto-managed while held upload-only
            t.holdAuto = true;
        const bool wasAuto = t.guard.autoManaged && !t.uploadHold, ran = wasJudged && t.guard.paused;
        t.guard = Torrent::Guard{};   // [btfix11-618] it holds no more (setAutoManaged)
        if (wasAuto)   // (also one setAutoManaged put off while it was held)
            setAutoManaged(t, "the rows of Transfers");
        if (ran)
            runNow(t, "the rows of Transfers");
    } else if (t.later) {
        if (uploadOnlyFree(t))   // r5
            t.later->flags &= ~lt::torrent_flags::upload_mode;
        if (t.guard.autoManaged && t.uploadHold)   // [btaway-618] round 8 (as above)
            t.holdAuto = true;
        else if (t.guard.autoManaged)
            t.later->flags |= lt::torrent_flags::auto_managed;
    }
    t.guard = Torrent::Guard{};
    t.guard.seq = m_rowTellSeq;
    t.guard.sinceMs = m_clock.elapsed();
    if (wasJudged)
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "is named by the rows of Transfers again: it fetches again";
}

// at each tell (torrentsWithRows) and each round of statuses
void Worker::guardJudge()
{
    if (!m_expectRows)
        return;
    const qint64 now = m_clock.elapsed();
    const bool settled = m_rowsKnown && now - m_rowTellMs >= kSettledMs;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (guardExempt(t) || (!t.inSession && !t.later))
            continue;
        const bool named = m_rowsKnown && m_rowIds.contains(t.id);
        if (named) {
            if (t.guard.held)
                guardRelease(t);
            continue;
        }
        if (t.guard.held && t.guard.judged)
            continue;
        const bool told = settled && m_rowTellSeq > t.guard.seq;
        const bool long30 = t.guard.sinceMs > 0 && now - t.guard.sinceMs > kNoWordMs;
        const bool noTellSince = m_rowsKnown && m_rowTellSeq <= t.guard.seq;   // the last tell came before its add
        if (told || (long30 && noTellSince)) {   // judged by a tell (the last one, 30 s after its add: it did not name it)
            guardHold(t, told ? QString() : QStringLiteral("; no tell of the list for 30 s after its add"), t.haveStatus ? t.st.total_payload_download : 0);
        } else if (long30 && !m_rowsKnown && t.guard.held && !std::exchange(t.guard.waitSaid, true)) {
            // r2 no tell at all yet: nothing is judged. Upload only from its add, it fetches nothing meanwhile; not paused
            qCWarning(lcBt) << "torrent" << t.id.left(8) << "the list of Transfers has said nothing yet in 30 s: it stays upload only, nothing"
                            << "is fetched, and waits for it";
        }
    }
}

// r2 every place that runs a torrent again under libtorrent's queue (runAgain, the end of a rename): never one the guard
// holds or that no row names (libtorrent takes an auto-managed torrent out of upload mode by itself): what a release
// gives back instead
void Worker::setAutoManaged(Torrent &t, const char *who, Ask ask)
{
    if (t.leavingSoon)
        return;   // r6 it leaves: upload only until then (leavingSoon)
    // [btfix10-618] held for the shared list (holdUnsure, paused): libtorrent resumes a paused torrent that is made
    // auto-managed, so a file that left the list was served (the end of an upload hold, "it is whole", gave it back while
    // the list still waited for the disk). That hold's end gives it back (unsureAuto), as the guard's release does
    if (t.unsureHold) {
        t.unsureAuto = true;
        return;
    }
    if (m_expectRows && !guardExempt(t) && (t.guard.judged || (m_rowsKnown && !m_rowIds.contains(t.id)))) {
        t.guard.autoManaged = true;
        return;
    }
    if (refuseRun(t, who, ask))   // [btfix11-618] libtorrent would run it
        return;
    t.h.set_flags(lt::torrent_flags::auto_managed);
}

// r2 the rows of downloads added since the last tell (DownloadEngine: at its adopt, when its torrent is known): only
// what they add. It lets go what it names; it judges nothing (a full tell does)
void Worker::rowsAdded(const QStringList &ids)
{
    if (!m_rowsKnown)
        return;   // the first full tell has them
    for (const QString &id : ids)
        m_rowIds.insert(id);
    for (const QString &id : ids)
        if (Torrent *t = find(id); t && t->guard.held && !guardExempt(*t))
            guardRelease(*t);
    streamRowsNamed();
}

// r2 a torrent under the stream folder is restricted only while no row names it (restoreRecord, setStreamCacheDir): a
// tell that names it (a stream kept as a download, its row told after the stream folder) lets it go, whatever came first
void Worker::streamRowsNamed()
{
    bool any = false;
    for (auto &kv : m_t) {
        Torrent &t = kv.second;
        if (!t.streamByCache || !m_rowIds.contains(t.id))
            continue;
        t.streamOn = t.streamRestrict = t.streamByCache = false;
        t.streamPieces.clear();
        if (t.inSession && t.h.is_valid() && t.ti)
            applyStreamPriorities(t, true);
        else if (t.later)
            t.later->piece_priorities.clear();
        qCInfo(lcBt) << "torrent" << t.id.left(8) << "under the stream folder is named by a row: it fetches as its row wants";
        any = true;
    }
    if (any)
        applyStreamPeers();
}

void Worker::guardWatch(Torrent &t, const lt::torrent_status &s)
{
    const qint64 before = t.guard.payload;
    t.guard.payload = s.total_payload_download;
    if (s.total_payload_download <= before || t.removing || t.leavingOnly || t.leavingSoon)   // (r6 leavingSoon: the blocks under way at the click)
        return;
    const bool upOnly = t.rec.noRow || !t.rec.seededPath.isEmpty();
    if (upOnly && !std::exchange(t.guard.upOnlySeen, true))
        return;   // what came before is its row's (a torrent that went on without its row just now)
    if (!upOnly)
        t.guard.upOnlySeen = false;
    if (!m_expectRows && !upOnly)
        return;
    if (t.guard.held && m_clock.elapsed() - t.guard.heldMs < 3000)
        return;   // the blocks under way when it was held
    if (t.streamOn && t.streamRestrict && !upOnly)
        return;   // a stream: only the pieces the engine names while a player reads
    if (!upOnly && !t.guard.held && m_rowsKnown && m_rowIds.contains(t.id))
        return;   // a row's
    if (!upOnly && !t.guard.held && !(m_rowsKnown && m_rowTellSeq > t.guard.seq))
        return;   // not judged yet (no tell after its add): guardJudge does
    if (!upOnly && !m_rowsKnown) {   // r2 no tell at all yet: upload only again (libtorrent left it), never paused
        if (t.inSession && t.h.is_valid())
            t.h.set_flags(lt::torrent_flags::upload_mode);
        qCWarning(lcBt) << "torrent" << t.id.left(8) << "fetched" << (s.total_payload_download - before)
                        << "bytes before the list of Transfers said anything: upload only again";
        return;
    }
    guardHold(t, QString(), s.total_payload_download - before);
}

} // namespace bt
} // namespace mx
