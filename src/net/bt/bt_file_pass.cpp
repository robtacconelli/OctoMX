// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: [onepass-618] one read per shared file (docs/designs/one-pass-hashing.md), the BitTorrent side.
//
// The library reads a shared file once and gives the SHA-1 of every piece of its torrent (mx::FilePass, BtPieces):
// a library seed (bt/seedLibrary) is made of them without a read here. The .torrent is the one startSeed() makes after
// its read (the same name, length, piece length, pieces and creator: the same info-hash), and it goes the same way
// from there (onSeedHashed(): seed mode, record, .torrent, resume data). A file the library did not read in its own
// pass is asked of it (askFilePass, one catch-up read there); the plugin reads a library file itself only when the
// library says it will not (startSeed(), as before).
//
// A library seed keeps the library's key of its file's content (Record::contentKey: size and SHA-1): a file listed at
// a new place with that key and the torrent's name is its file moved, and the torrent goes on from there without a read
// (keySeeds(), then the [seedcopy-618] way: seedFromCopy()).
//
// r2: a pass for a file not listed yet makes its torrent at once (the library shares it now); only before the plugin's
// first list (the start: the seeds of before are not known yet) is it kept for that list.
#include "bt_plugin_impl.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>

#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/torrent_info.hpp>

#include "mx/log_text.h"
#include "mx/settings_keys.h"

namespace mx {
namespace bt {

QString BtPlugin::contentKeyOf(qint64 size, const FileHashes &h)
{
    if (size <= 0 || h.sha1.size() != 20)
        return QString();
    return QString::number(size) + QLatin1Char('-') + QString::fromLatin1(h.sha1.toHex());
}

QByteArray BtPlugin::torrentFromPieces(const QString &name, qint64 size, qint64 pieceLength, const QList<QByteArray> &pieces,
                                       const QString &creator, QString *why)
{
    auto fail = [why](const QString &w) {
        if (why)
            *why = w;
        return QByteArray();
    };
    if (size <= 0)
        return fail(QStringLiteral("an empty file"));
    try {
        // as startSeed(): one file, libtorrent's own piece size, v1
        std::vector<lt::create_file_entry> files;
        files.emplace_back(name.toStdString(), size);
        lt::create_torrent ct(std::move(files), 0, lt::create_torrent::v1_only);
        const int n = ct.num_pieces();
        if (ct.piece_length() != pieceLength || n != pieces.size())
            return fail(QStringLiteral("%1 pieces of %2 bytes given, the torrent has %3 of %4")
                            .arg(QString::number(pieces.size()), QString::number(pieceLength), QString::number(n),
                                 QString::number(ct.piece_length())));
        for (int i = 0; i < n; ++i) {
            const QByteArray &p = pieces.at(i);
            if (p.size() != int(lt::sha1_hash::size()))
                return fail(QStringLiteral("piece %1 has a hash of %2 bytes").arg(QString::number(i), QString::number(p.size())));
            ct.set_hash(lt::piece_index_t(i), lt::sha1_hash(p.constData()));
        }
        ct.set_creator(creator.toStdString().c_str());
        const lt::entry e = ct.generate();
        std::vector<char> v;
        lt::bencode(std::back_inserter(v), e);
        return QByteArray(v.data(), int(v.size()));
    } catch (const std::exception &e) {
        return fail(QString::fromLocal8Bit(e.what()));
    }
}

int BtPlugin::filePassWants() const
{
    if (!m_inited || m_isHidden || m_privateFrozen || !m_ctx.settings
        || !m_ctx.settings->value(QString(keys::bt::SeedLibrary)).toBool())
        return 0;
    return FilePass::BtPieces;
}

void BtPlugin::takeFilePass(const FilePass &pass)
{
    // the path as the list spells it is known as applyList() knows it; else the library's look on its thread
    QString c = m_canon.value(pass.path);
    if (c.isEmpty())
        c = !pass.canonPath.isEmpty() ? QDir::cleanPath(pass.canonPath) : canonOrClean(pass.path);
    const bool asked = m_asked.remove(c);
    auto unask = [&] {   // no longer waiting: the next list asks again (or reads)
        if (asked)
            m_hashing.remove(c);
    };
    if (!(pass.kinds & FilePass::BtPieces)) {
        if (asked && (pass.asked & FilePass::BtPieces))
            qCInfo(lcBt) << "[onepass-618] the library's read of" << userText(c) << "gave no pieces: asked again with the next list";
        return unask();
    }
    if (!filePassWants() || pass.size <= 0)
        return unask();
    if (!asked && m_hashing.contains(c))   // read here now (the fallback): that read makes its torrent
        return;
    const QString existing = m_seeds.idOf(c);
    bool replaces = false;   // r2: the pass is of other content than the seed at this place was made of
    if (!existing.isEmpty() && m_snap.contains(existing)) {   // a seed is never made again
        const TorrentSnapshot s = m_snap.value(existing);
        const QString key = contentKeyOf(pass.size, pass.hashes);
        const QString had = m_seedKeys.value(existing);
        replaces = !key.isEmpty() && !had.isEmpty() && had != key && s.seededPath == c;
    }
    if (!existing.isEmpty() && m_snap.contains(existing) && !replaces) {
        const TorrentSnapshot s = m_snap.value(existing);
        const QString key = contentKeyOf(pass.size, pass.hashes);
        // one made by 6.17 without the key: its file at its place, as its torrent was made
        if (!key.isEmpty() && !m_seedKeys.contains(existing) && s.seededPath == c && s.seededMtimeMs > 0
            && s.seededMtimeMs == pass.mtimeMs && s.totalSize == pass.size) {
            m_seedKeys.insert(existing, key);
            Worker *w = m_worker;
            toWorker([w, existing, key] { w->setSeedKey(existing, key); });
        }
        return unask();
    }
    if (m_libraryDupes.contains(c))
        return unask();
    // [seed-611] with the torrent it came from, or a file of a private torrent: never a torrent of OctoMX (asked before
    // one is made; onSeedHashed() asks again)
    if (offeredByOrigin(c, pass.size, pass.path) || m_privateFrozen)
        return unask();
    QString why;
    const QString creator = QStringLiteral("%1 %2").arg(m_cfg.clientName, m_cfg.clientVersion);
    const QByteArray torrent = torrentFromPieces(QFileInfo(pass.path).fileName(), pass.size, pass.pieceLength, pass.pieces, creator, &why);
    if (torrent.isEmpty()) {
        qCWarning(lcBt) << "[onepass-618] no torrent made of the pieces the library gave for" << userText(c) << ":" << why
                        << "; the file is read here with the next list";
        m_passBad.insert(c);
        return unask();
    }
    const QString key = contentKeyOf(pass.size, pass.hashes);
    // r2: the file at a seed's place read again by the library with other hashes (its content changed): the list that
    // shows the new hashes ends the old torrent (applyList), and this torrent is made then, of this read
    if (replaces || (!asked && !m_haveShared)) {   // or before the first list (the start): the seeds of before not known yet
        keepPushed(c, torrent, pass.size, pass.mtimeMs, key);
        return;
    }
    // [onepass-618] r2: a file the library shares now (it has just read it; the list that names it comes after the
    // library's next turn, up to minutes with a big library): its torrent at once, never kept waiting (a waiting room
    // that drops passes made those files be read again). The list confirms it or ends it; one made before this read
    // that does not name it yet leaves it alone (m_madeAhead)
    if (!asked && !m_seedWanted.contains(c)) {
        m_seedWanted.insert(c);
        m_madeAhead.insert(c, m_listsNumbered && pass.listsBefore ? pass.listsBefore : m_lastSharedNo);
    }
    makeFromPushed(c, torrent, pass.mtimeMs, key);
}

// r3: a list the same as the last one is given all the same when it is the first made after a torrent made at once
// (m_madeAhead): without the file it ends that torrent
bool BtPlugin::takeListNumber(quint64 number)
{
    m_listNoNext = number;
    for (auto it = m_madeAhead.cbegin(); it != m_madeAhead.cend(); ++it)
        if (number > it.value())
            return true;
    return false;
}

void BtPlugin::makeFromPushed(const QString &c, const QByteArray &torrent, qint64 mtimeMs, const QString &key)
{
    ++m_counts.seedPushed;
    m_passBad.remove(c);
    m_madePath = c;
    m_madeKey = key;
    onSeedHashed(c, torrent, QString(), mtimeMs);   // as after a read
    m_madePath.clear();
    m_madeKey.clear();
}

void BtPlugin::keepPushed(const QString &c, const QByteArray &torrent, qint64 size, qint64 mtimeMs, const QString &key)
{
    dropPushed(c);
    if (torrent.size() > kPushedMaxBytes)
        return;
    const qint64 now = m_clock.elapsed();
    while (!m_pushed.isEmpty() && m_pushedBytes + torrent.size() > kPushedMaxBytes) {
        auto oldest = m_pushed.begin();
        for (auto it = m_pushed.begin(); it != m_pushed.end(); ++it)
            if (it->atMs < oldest->atMs)
                oldest = it;
        m_pushedBytes -= oldest->torrent.size();
        m_pushed.erase(oldest);
    }
    m_pushed.insert(c, Pushed{torrent, size, mtimeMs, key, 0, now});
    m_pushedBytes += torrent.size();
}

void BtPlugin::dropPushed(const QString &c)
{
    const auto it = m_pushed.find(c);
    if (it == m_pushed.end())
        return;
    m_pushedBytes -= it->torrent.size();
    m_pushed.erase(it);
}

bool BtPlugin::usePushed(const SharedFile &f, const QString &c)
{
    const auto it = m_pushed.constFind(c);
    if (it == m_pushed.cend())
        return false;
    const Pushed p = it.value();
    dropPushed(c);
    if (p.size != f.size || p.mtimeMs != (f.mtime.isValid() ? f.mtime.toMSecsSinceEpoch() : -1))
        return false;   // the file changed since it was read
    makeFromPushed(c, p.torrent, p.mtimeMs, p.key);
    return true;
}

bool BtPlugin::askLibrary(const SharedFile &f, const QString &c)
{
    if (!m_ctx.library || m_isHidden || m_passBad.contains(c))
        return false;
    if (!m_ctx.library->askFilePass(f, FilePass::BtPieces))
        return false;
    m_hashing.insert(c);
    m_asked.insert(c);
    ++m_counts.seedAsks;
    return true;
}

void BtPlugin::agePushed()
{
    if (m_pushed.isEmpty())
        return;
    if (!filePassWants()) {
        m_pushed.clear();
        m_pushedBytes = 0;
        return;
    }
    for (auto it = m_pushed.begin(); it != m_pushed.end();) {
        if (++it->lists > kPushedLists) {
            m_pushedBytes -= it->torrent.size();
            it = m_pushed.erase(it);
        } else {
            ++it;
        }
    }
}

QString BtPlugin::seedKeyFor(const QString &path, qint64 size, qint64 mtimeMs) const
{
    if (!m_madePath.isEmpty())   // made of the pieces of a read of the library: its key
        return path == m_madePath ? m_madeKey : QString();
    const auto it = m_listedKeys.constFind(path);   // read here: the list's key, when the file is as listed
    if (it == m_listedKeys.cend() || it->size != size || it->mtimeMs <= 0 || it->mtimeMs != mtimeMs)
        return QString();
    return it->key;
}

void BtPlugin::wSeedKeys(const QHash<QString, QString> &keys)
{
    for (auto it = keys.cbegin(); it != keys.cend(); ++it)
        if (!m_seedKeys.contains(it.key()))
            m_seedKeys.insert(it.key(), it.value());
}

// applyList(), before the seeds are judged against the list: the content keys of the list's files; a seed of 6.17 gets
// the key of its file when that is listed at its place with the size and time its torrent was made with; and a seed
// whose places all left the list (or are away) while a file with its content key and its name is listed at a place it
// does not seed yet: that place is noted as a copy read now (m_copyRead), so the [seedcopy-618] way carries the torrent
// there (seedFromCopy(): the same info-hash, no read). Nothing here asks the disk
void BtPlugin::keySeeds(const QList<SharedFile> &files, const QSet<QString> &paths)
{
    // r2: the key of a file listed as before (size, time, SHA-1) is the one of the last list: made only for the others
    // (48,000 files: about 30 ms of the window's thread at every list, 15 with this)
    QHash<QString, ListedKey> keys;
    keys.reserve(files.size());
    for (const SharedFile &f : files) {
        if (f.size <= 0 || f.hashes.sha1.size() != 20)
            continue;
        const QString c = m_canon.value(f.path);
        const qint64 mtimeMs = f.mtime.isValid() ? f.mtime.toMSecsSinceEpoch() : -1;
        const auto was = m_listedKeys.constFind(c);
        if (was != m_listedKeys.cend() && was->size == f.size && was->mtimeMs == mtimeMs && was->sha1 == f.hashes.sha1)
            keys.insert(c, *was);
        else
            keys.insert(c, ListedKey{contentKeyOf(f.size, f.hashes), f.size, mtimeMs, f.hashes.sha1});
    }
    m_listedKeys.swap(keys);
    for (auto it = m_seedKeys.begin(); it != m_seedKeys.end();)
        it = m_snap.contains(it.key()) ? std::next(it) : m_seedKeys.erase(it);
    QList<QPair<QString, QString>> adopted;
    for (auto s = m_snap.cbegin(); s != m_snap.cend(); ++s) {
        if (s->seededPath.isEmpty() || m_seedKeys.contains(s.key()))
            continue;
        const auto k = m_listedKeys.constFind(s->seededPath);
        if (k == m_listedKeys.cend())
            continue;
        const auto ti = m_seedTi.value(s.key());
        const qint64 size = ti && ti->is_valid() ? ti->total_size() : s->totalSize;
        if (size <= 0 || size != k->size || s->seededMtimeMs <= 0 || s->seededMtimeMs != k->mtimeMs)
            continue;
        adopted << qMakePair(s.key(), k->key);
    }
    for (const auto &a : std::as_const(adopted)) {
        m_seedKeys.insert(a.first, a.second);
        Worker *w = m_worker;
        toWorker([w, id = a.first, key = a.second] { w->setSeedKey(id, key); });
    }
    if (!filePassWants() || m_seedKeys.isEmpty() || m_listedKeys.isEmpty())
        return;
    QMultiHash<QString, QString> idsOf;   // content key -> library seeds
    for (auto it = m_seedKeys.cbegin(); it != m_seedKeys.cend(); ++it)
        idsOf.insert(it.value(), it.key());
    for (auto l = m_listedKeys.cbegin(); l != m_listedKeys.cend(); ++l) {
        const QString &c = l.key();
        if (l->size <= 0 || l->mtimeMs <= 0 || !paths.contains(c))
            continue;
        if (offeredByOrigin(c, l->size))   // r2: a file of a torrent it came from (or a private one) is nobody's copy
            continue;
        for (auto i = idsOf.constFind(l->key); i != idsOf.cend() && i.key() == l->key; ++i) {
            const QString &id = i.value();
            const TorrentSnapshot s = m_snap.value(id);
            if (s.seededPath == c)   // at its place
                break;
            const auto ti = m_seedTi.value(id);
            if (s.seedPaused || !ti || !ti->is_valid() || ti->num_files() != 1 || ti->total_size() != l->size
                || QString::fromStdString(ti->name()) != QFileInfo(c).fileName())
                continue;   // another name: another torrent (read as a file of its own)
            if (m_seeds.anyPathIn(id, paths))   // a place of it is listed: c is a copy, read as before
                break;
            if (m_seeds.hasPath(c))
                break;
            qCInfo(lcBt) << "[onepass-618]" << userText(c) << "has the content and name of" << id
                         << "whose file left its place: the torrent goes on from there without a read";
            m_seeds.note(c, id);
            m_copyRead.insert(c, CopyRead{id, l->size, l->mtimeMs});
            ++m_counts.seedMoved;
            break;
        }
    }
}

// ------------------------------------------------------------------------------------------------ worker
void Worker::setSeedKey(const QString &id, const QString &key)
{
    Torrent *t = find(id);
    if (!t || t->removing || !librarySeed(*t) || t->rec.contentKey == key)
        return;
    t->rec.contentKey = key;
    persistRecord(*t);
}

bool Worker::seedModeForTests(const QString &id)
{
    const Torrent *t = find(id);
    return t && t->inSession && t->h.is_valid() && (t->h.flags() & lt::torrent_flags::seed_mode);
}

} // namespace bt
} // namespace mx
