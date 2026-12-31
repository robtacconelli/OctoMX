// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/upload_tracker.h"
#include "core/dao.h"
#include "core/library.h"
#include "core/log.h"

#include "mx/settings_keys.h"

namespace mx {

UploadTracker::UploadTracker(Settings *settings, QObject *parent)
    : QObject(parent)
    , m_settings(settings)
{
    m_flush.setInterval(500);
    connect(&m_flush, &QTimer::timeout, this, [this] {
        bool any = false;
        // over a copy of the order, each item found again and sent as a copy: a slot of uploadChanged can add or
        // remove uploads (a plugin that reports at once), which changes m_order and moves the items
        const QStringList order = m_order;
        for (const QString &id : order) {
            const auto it = m_items.find(id);
            if (it == m_items.end() || !it->dirty) continue;
            it->dirty = false;
            any = true;
            const TransferInfo info = it->info;
            emit uploadChanged(info);
        }
        if (!any) m_flush.stop();
    });
    m_clock.start();
    m_clear.setSingleShot(true);
    connect(&m_clear, &QTimer::timeout, this, &UploadTracker::clearDue);
    if (m_settings)
        connect(m_settings, &Settings::changed, this, [this](const QString &key, const QVariant &) {
            if (key == keys::transfers::AutoClearUploads || key == keys::transfers::ClearCompleteUploadsSec
                || key == keys::transfers::ClearIncompleteUploads || key == keys::transfers::ClearIncompleteUploadsSec)
                scheduleClear();
        });
}

// [iss-47] audit point 4 -------------------------------------------------------------------- totals per network
namespace {
const Net kUploadNets[] = {Net::ED2K, Net::Kad, Net::Gnutella, Net::BitTorrent, Net::Overlay, Net::Soulseek, Net::Ed3k, Net::Http, Net::Web, Net::Rats};
QString bytesKey(Net n) { return QStringLiteral("uploaded.") + netShortName(n); }
QString sessionsKey(Net n) { return QStringLiteral("uploads.") + netShortName(n); }
}

void UploadTracker::setDatabase(Database *db)
{
    m_db = db;
    if (!db) return;
    StatsDao stats(db);
    for (Net n : kUploadNets) {
        NetUploads u = m_perNet.value(n);
        u.bytes = stats.get(bytesKey(n)) + u.bytesThisRun;
        u.sessions = stats.get(sessionsKey(n)) + u.sessionsThisRun;
        if (u.bytes > 0 || u.sessions > 0) m_perNet.insert(n, u);
    }
}

QString UploadTracker::makeId(NetworkPlugin *p, const QString &pluginId)
{
    return QStringLiteral("up:") + netShortName(p->net()) + QLatin1Char(':') + pluginId;
}

void UploadTracker::attach(NetworkPlugin *plugin)
{
    if (!plugin) return;
    connect(plugin, &NetworkPlugin::uploadChanged, this, [this, plugin](const TransferInfo &t) { onChanged(plugin, t); });
    connect(plugin, &NetworkPlugin::uploadFinished, this, [this, plugin](const QString &id) { onFinished(plugin, id); });
}

void UploadTracker::countBytes(NetworkPlugin *p, const QString &id, const TransferInfo &t)
{
    if (p->net() == Net::BitTorrent || t.hashes.isEmpty()) return;
    const bool ended = t.state == TransferState::Completed || isIncompleteEnd(t.state);
    qint64 &counted = m_counted[id];
    // fewer bytes than before: a running upload began again from 0, a closed one corrects itself
    const qint64 more = t.done < counted && !ended ? t.done : t.done - counted;
    counted = t.done;
    if (more != 0) emit bytesSent(t.hashes, more);
}

// [uprow-618] ------------------------------------------------------------------- one row per user and file
QString UploadTracker::userKey(NetworkPlugin *p, const TransferInfo &t)
{
    const QString user = t.uploadUser.isEmpty() ? t.peer.id : t.uploadUser;
    return user.isEmpty() ? QString() : netShortName(p->net()) + QLatin1Char('|') + user;
}

bool UploadTracker::sameFile(const TransferInfo &a, const TransferInfo &b)
{
    if (a.size != b.size) return false;
    if (a.hashes.isEmpty() && b.hashes.isEmpty()) return !a.savePath.isEmpty() && a.savePath == b.savePath;
    return a.hashes.matches(b.hashes);
}

// the ended row of this user and file that a new upload goes on in (the one that ended last), or none
UploadTracker::Item *UploadTracker::endedRowFor(const QString &user, const TransferInfo &t)
{
    if (user.isEmpty()) return nullptr;
    Item *best = nullptr;
    for (auto r = m_byUser.constFind(user); r != m_byUser.constEnd() && r.key() == user; ++r) {
        const auto it = m_items.find(r.value());
        if (it == m_items.end() || !it->finished || !sameFile(it->info, t)) continue;
        if (!best || it->endedMs > best->endedMs) best = &it.value();
    }
    return best;
}

void UploadTracker::show(Item &item, TransferInfo info)
{
    item.sent = info.done;
    info.id = item.info.id;
    info.added = item.info.added;   // the first session's
    if (item.base > 0) {
        info.done += item.base;
        if (!info.sources.isEmpty()) info.sources[0].bytes += item.base;
    }
    item.info = info;
}

void UploadTracker::backToItsEnd(Item &item)
{
    item.info = item.before;
    item.before = TransferInfo();
    item.taken = false;
    item.finished = true;
    item.dirty = false;
    item.sent = 0;
    item.endedMs = item.beforeEndedMs;   // the clock of "Clear ... after" counts from its real end
}

void UploadTracker::onChanged(NetworkPlugin *p, const TransferInfo &t)
{
    const QString key = makeId(p, t.id);
    countBytes(p, key, t);
    TransferInfo info = t;
    info.isUpload = true;
    info.uploadUser.clear();   // [uprow-618] the tracker's alone: no row carries it on
    if (info.networks.isEmpty()) info.networks << p->net();
    if (info.peer.net == Net::Unknown && !info.peer.id.isEmpty()) info.peer.net = p->net();
    if (info.statusText.isEmpty()) info.statusText = transferStateTyped(info.state);
    if (!info.added.isValid()) info.added = QDateTime::currentDateTime();
    const auto row = m_rowOf.constFind(key);
    if (row == m_rowOf.constEnd()) {
        const QString user = userKey(p, t);
        if (Item *old = endedRowFor(user, info)) {
            // [uprow-618] the next upload of this user on this file: its ended row goes on
            old->before = old->info;
            old->beforeEndedMs = old->endedMs;
            old->taken = true;
            old->base = old->info.done;
            old->finished = false;
            old->dirty = false;
            old->plugin = p;
            old->pluginId = t.id;
            old->session = key;
            old->sessions << key;
            old->began = info.added;
            m_rowOf.insert(key, old->info.id);
            show(*old, info);
            const TransferInfo out = old->info;   // a copy: the slots may add uploads
            emit uploadChanged(out);
            scheduleClear();   // it no longer leaves by the clock
            return;
        }
        info.id = key;
        Item item;
        item.info = info;
        item.plugin = p;
        item.pluginId = t.id;
        item.session = key;
        item.sessions << key;
        item.user = user;
        item.sent = t.done;
        item.began = info.added;
        m_items.insert(key, item);
        m_order << key;
        m_rowOf.insert(key, key);
        if (!user.isEmpty()) m_byUser.insert(user, key);
        emit uploadAdded(info);
        return;
    }
    auto it = m_items.find(*row);
    if (it == m_items.end() || it->finished || it->session != key) return;   // a late word of an ended session
    if (it->taken && it->sent == 0 && t.done == 0 && !sameFile(it->before, info)) {
        // [uprow-618] the session went on to another file under its id before it sent anything (a queued eD2k client
        // that asks for another one): the row stays with its file as it had ended, the session gets a row of its own
        Item item;
        item.plugin = p;
        item.pluginId = t.id;
        item.session = key;
        item.sessions << key;
        item.user = it->user;
        item.sent = t.done;
        item.began = it->began;
        info.id = key;
        info.added = it->began;
        item.info = info;
        it->sessions.removeAll(key);
        backToItsEnd(*it);
        const TransferInfo ended = it->info;
        m_items.insert(key, item);   // (`it` is not used after this)
        m_order << key;
        m_rowOf.insert(key, key);
        if (!item.user.isEmpty()) m_byUser.insert(item.user, key);
        emit uploadChanged(ended);
        if (m_items.contains(key)) emit uploadAdded(info);
        scheduleClear();
        return;
    }
    if (info.priority == 0) info.priority = it->info.priority;   // [glue-2] set via setPriority()
    show(*it, info);
    it->dirty = true;
    if (!m_flush.isActive()) m_flush.start();
}

void UploadTracker::onFinished(NetworkPlugin *p, const QString &pluginId)
{
    const QString key = makeId(p, pluginId);
    m_counted.remove(key);
    const auto row = m_rowOf.constFind(key);
    if (row == m_rowOf.constEnd()) return;
    const QString id = *row;
    auto it = m_items.find(id);
    if (it == m_items.end() || it->finished || it->session != key) return;
    const TransferState endedAs = it->info.state;   // [iss-47] before it is made "Complete" / "Finished" below
    const qint64 sent = it->sent;                   // [uprow-618] of this session
    if (sent == 0 && it->info.state != TransferState::Error) {
        // [glue-3] a client that only waited in our queue (left, purged, cancelled): no row
        // [core-5] the same for any upload that ended without sending a byte ("Complete 0 of ...")
        if (!it->taken) {
            remove(id);
            return;
        }
        // [uprow-618] in a row that had ended before: that end again
        backToItsEnd(*it);
        const TransferInfo out = it->info;
        emit uploadChanged(out);
        scheduleClear();
        return;
    }
    it->finished = true;
    it->dirty = false;
    it->taken = false;
    it->before = TransferInfo();
    it->endedMs = m_clock.elapsed();
    TransferInfo &info = it->info;
    info.rateUpBps = 0;
    info.shownUpBps = 0;   // [upspeed-618]
    info.rateDownBps = 0;
    info.etaSec = -1;
    // [uprow-618] one session sent the whole file: the sum of several sessions does not say that the user has it all
    // (a part may have gone twice)
    const bool whole = info.size > 0 && sent >= info.size;
    if (info.state != TransferState::Error && info.state != TransferState::Cancelled
        && info.state != TransferState::TimedOut) {
        // [up-1] "Complete" only for an upload that sent the whole file. Any other end is the
        // classic "Finished" (the downloader got what it asked for: one range of a multi-source
        // download, a request of a Gnutella / eD2k client), or the plugin's own last word when its
        // final report already said how it ended ("Finished", "Cancelled by remote ...").
        const bool pluginFinal = info.state == TransferState::Completed && !info.statusText.isEmpty()
                                 && info.statusText != transferStateText(TransferState::Completed);
        info.state = TransferState::Completed;
        if (whole) info.statusText = transferStateTyped(TransferState::Completed);
        else if (!pluginFinal) info.statusText = finishedUploadText();
    }
    info.completed = QDateTime::currentDateTime();
    if (m_library && sent > 0) m_library->recordUpload(info.hashes, sent);
    if (sent > 0) {   // [iss-47] audit point 4: one line (no name, no address, no hash), and the totals
        const Net net = p->net();
        const char *how = endedAs == TransferState::Cancelled ? "cancelled"
                          : endedAs == TransferState::TimedOut ? "timed out"
                          : endedAs == TransferState::Error    ? "error"
                          : whole                              ? "whole file"
                                                               : "finished";
        const qint64 ms = it->began.isValid() ? qMax<qint64>(0, it->began.msecsTo(info.completed)) : 0;
        qCInfo(lcCore).noquote() << "upload ended:" << netShortName(net) << sent << "bytes in" << QString::number(double(ms) / 1000.0, 'f', 1)
                                 << "s," << how;
        NetUploads &u = m_perNet[net];
        const bool counted = net != Net::BitTorrent;   // [iss-47] round 3: addTorrentBytes
        if (counted) {
            u.bytes += sent;
            u.bytesThisRun += sent;
        }
        ++u.sessions;
        ++u.sessionsThisRun;
        if (m_db) {
            StatsDao stats(m_db);
            if (counted) stats.add(bytesKey(net), sent);
            stats.add(sessionsKey(net), 1);
        }
    }
    const TransferInfo out = info;   // a copy: the slots may add uploads, which moves the item `info` is in
    emit uploadChanged(out);
    scheduleClear();
}

void UploadTracker::addTorrentBytes(qint64 bytes)
{
    if (bytes <= 0) return;
    NetUploads &u = m_perNet[Net::BitTorrent];
    u.bytes += bytes;
    u.bytesThisRun += bytes;
    if (m_db) StatsDao(m_db).add(bytesKey(Net::BitTorrent), bytes);
}

qint64 UploadTracker::clearDueMs(const Item &item) const
{
    if (!item.finished || !m_settings) return -1;
    const bool incomplete = isIncompleteEnd(item.info.state);
    if (!m_settings->b(incomplete ? keys::transfers::ClearIncompleteUploads : keys::transfers::AutoClearUploads)) return -1;
    const int sec = m_settings->i(incomplete ? keys::transfers::ClearIncompleteUploadsSec : keys::transfers::ClearCompleteUploadsSec);
    return item.endedMs + qint64(qMax(0, sec)) * 1000;
}

void UploadTracker::scheduleClear()
{
    qint64 next = -1;
    for (const Item &item : std::as_const(m_items)) {
        const qint64 due = clearDueMs(item);
        if (due >= 0 && (next < 0 || due < next)) next = due;
    }
    if (next < 0) m_clear.stop();
    else m_clear.start(int(qBound(qint64(0), next - m_clock.elapsed(), qint64(3600 * 1000))));
}

void UploadTracker::clearDue()
{
    const qint64 now = m_clock.elapsed();
    const QStringList ids = m_order;
    for (const QString &id : ids) {
        const auto it = m_items.constFind(id);
        if (it == m_items.constEnd()) continue;
        const qint64 due = clearDueMs(*it);
        if (due >= 0 && due <= now) remove(id);
    }
    scheduleClear();
}

void UploadTracker::remove(const QString &id)
{
    const auto it = m_items.constFind(id);
    if (it == m_items.constEnd()) return;
    // [uprow-618] with everything that led to it: the next upload of its user is a new row from zero
    for (const QString &session : it->sessions) m_rowOf.remove(session);
    if (!it->user.isEmpty()) m_byUser.remove(it->user, id);
    m_items.erase(it);
    m_order.removeAll(id);
    emit uploadRemoved(id);
}

QList<TransferInfo> UploadTracker::uploads() const
{
    QList<TransferInfo> out;
    out.reserve(m_order.size());
    for (const QString &id : m_order) {   // [iss-6] one copy of each (value() copied the whole item first)
        const auto it = m_items.constFind(id);
        if (it != m_items.constEnd()) out << it->info;
    }
    return out;
}

int UploadTracker::inContactCount() const
{
    int n = 0;
    for (const Item &item : m_items) {
        const TransferState s = item.info.state;
        if (s == TransferState::Transferring || s == TransferState::Queued || s == TransferState::Connecting) ++n;
    }
    return n;
}

bool UploadTracker::upload(const QString &id, TransferInfo *out) const
{
    auto it = m_items.constFind(id);
    if (it == m_items.constEnd()) return false;
    if (out) *out = it->info;
    return true;
}

void UploadTracker::cancelUpload(const QString &id)
{
    auto it = m_items.find(id);
    if (it == m_items.end()) return;
    // [uprow-618] the session the row shows now; an ended row has nothing to stop
    if (!it->finished && it->plugin) {
        const QString pluginId = it->pluginId;   // a copy: the plugin reports the end while it is called
        NetworkPlugin *plugin = it->plugin;
        // the row leaves: an upload of its user that the plugin begins inside the call is a new row, not this one
        if (!it->user.isEmpty()) m_byUser.remove(it->user, id);
        plugin->cancelUpload(pluginId);   // (`it` is not used after this)
    }
    remove(id);
}

bool UploadTracker::startNow(const QString &id)
{
    auto it = m_items.find(id);
    if (it == m_items.end() || it->finished || !it->plugin) return false;
    return it->plugin->startUploadNow(it->pluginId);
}

bool UploadTracker::setPriority(const QString &id, int priority)
{
    auto it = m_items.find(id);
    if (it == m_items.end() || it->finished || !it->plugin) return false;
    const int p = qBound(-1, priority, 1);
    if (!it->plugin->setUploadPriority(it->pluginId, p)) return false;
    it = m_items.find(id);   // found again: the plugin may have reported the upload (onChanged) meanwhile
    if (it == m_items.end()) return true;
    it->info.priority = p;
    // [iss-3] the user's choice is shown at once (the Bandwidth Priority mark of the next menu), not at the next flush
    it->dirty = false;
    const TransferInfo info = it->info;
    emit uploadChanged(info);
    return true;
}

void UploadTracker::clearUpload(const QString &id)
{
    cancelUpload(id);
}

void UploadTracker::clearFinished()
{
    const QStringList ids = m_order;
    for (const QString &id : ids)
        if (m_items.value(id).finished) remove(id);
}

int UploadTracker::activeCount() const
{
    int n = 0;
    for (const Item &i : m_items)
        if (!i.finished) ++n;
    return n;
}

} // namespace mx
