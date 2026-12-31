// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/models/shared_model.h"

#include <QtCore/QDir>
#include <QtCore/QSet>
#include <QtCore/QTimer>
#include <algorithm>
#include <functional>
#include <utility>

#include "ui/kit/colors.h"
#include "ui/kit/format.h"
#include "ui/kit/icons.h"
#include "ui/kit/plain_text.h"
#include "ui/kit/theme.h"
#include "ui/models/roles.h"
#include "ui/models/search_model.h"
#include "ui/publish_texts.h"

namespace mx::ui {

namespace shared {
QString dirKey(const QString &path)
{
    QString k = QDir::fromNativeSeparators(path);
    while (k.size() > 1 && k.endsWith(QLatin1Char('/')) && !(k.size() == 3 && k.at(1) == QLatin1Char(':')))
        k.chop(1);
    return k;
}

QString displayDir(const QString &key)
{
    QString d = QDir::toNativeSeparators(key);
    if (!d.endsWith(QDir::separator()))
        d += QDir::separator();
    return d;
}
} // namespace shared

using namespace shared;

namespace {
QString parentKey(const QString &filePath)
{
    const QString k = QDir::fromNativeSeparators(filePath);
    const int slash = k.lastIndexOf(QLatin1Char('/'));
    if (slash < 0)
        return QString();
    if (slash == 0)
        return QStringLiteral("/");
    if (slash == 2 && k.at(1) == QLatin1Char(':'))
        return k.left(3);
    return k.left(slash);
}
} // namespace

SharedFilesModel::SharedFilesModel(QObject *parent) : QAbstractItemModel(parent)
{
    m_clock.start();
    connect(Colors::instance(), &Colors::changed, this, [this] {
        if (!m_folders.isEmpty())
            emit dataChanged(index(0, 0), index(int(m_folders.size()) - 1, ColumnCount - 1));
    });
}

QString SharedFilesModel::showId(Show s)
{
    switch (s) {
    case Show::Shared: return QStringLiteral("shared");
    case Show::Unshared: return QStringLiteral("unshared");
    case Show::Hashed: return QStringLiteral("hashed");     // [hashview-618]
    case Show::Waiting: return QStringLiteral("waiting");
    case Show::All: break;
    }
    return QStringLiteral("all");
}

SharedFilesModel::Show SharedFilesModel::showFromId(const QString &id)
{
    if (id == QLatin1String("shared")) return Show::Shared;
    if (id == QLatin1String("unshared")) return Show::Unshared;
    if (id == QLatin1String("hashed")) return Show::Hashed;     // [hashview-618]
    if (id == QLatin1String("waiting")) return Show::Waiting;
    return Show::All;
}

namespace {
// [unshared-617] shared again and not listed yet: a shared file waiting for its hashes (a folder: its row, its files
// come with the library's scan); the rest are greyed rows
void mergeUnshared(QList<SharedFile> &files, const QList<UnsharedPath> &unshared, QList<UnsharedPath> &grey, QStringList &againFolders)
{
    if (unshared.isEmpty())
        return;
    QSet<QString> listed;
    listed.reserve(files.size());
    for (const SharedFile &f : std::as_const(files))
        listed.insert(f.path);
    for (const UnsharedPath &u : unshared) {
        if (!u.again) {
            if (!listed.contains(u.path))
                grey << u;
            continue;
        }
        if (u.folder) {
            againFolders << dirKey(u.path);
        } else if (!listed.contains(u.path)) {
            SharedFile f;
            f.path = u.path;
            f.name = QDir::fromNativeSeparators(u.path).section(QLatin1Char('/'), -1).normalized(QString::NormalizationForm_C);
            f.size = qMax<qint64>(0, u.size);
            f.mtime = u.mtime;
            f.type = mediaTypeForFileName(f.name);
            f.hashed = false;
            files << f;
            listed.insert(u.path);
        }
    }
}

bool folderLess(const QString &a, const QString &b)
{
    const int c = a.compare(b, Qt::CaseInsensitive);
    return c != 0 ? c < 0 : a < b;
}

bool sameUnshared(const UnsharedPath &a, const UnsharedPath &b)
{
    return a.path == b.path && a.folder == b.folder && a.size == b.size && a.mtime == b.mtime && a.again == b.again;
}

// [hashview-618] the library's lists share their texts with the ones before (copies of its records): the same text is
// told at once, without reading its characters (50,000 files: a few ms each time)
bool sameText(const QString &a, const QString &b)
{
    return (a.size() == b.size() && a.constData() == b.constData()) || a == b;
}

// [hashview-618] what a row shows of a file (its other fields only reach the menu, read when it opens)
bool sameRow(const SharedFile &a, const SharedFile &b)
{
    return a.hashed == b.hashed && a.size == b.size && a.bitrateKbps == b.bitrateKbps && a.durationSec == b.durationSec
        && a.sampleRateHz == b.sampleRateHz;
}
} // namespace

bool SharedFilesModel::listed(const SharedFile &f) const
{
    switch (m_show) {
    case Show::All:
    case Show::Shared: return true;
    case Show::Unshared: return false;
    case Show::Hashed: return f.hashed;
    case Show::Waiting: return !f.hashed;
    }
    return true;
}

bool SharedFilesModel::kidLess(int a, int b) const
{
    auto nameOf = [this](int kid) -> QString {
        if (kid >= 0)
            return m_files.at(kid).name;
        return QDir::fromNativeSeparators(m_grey.at(-1 - kid).path).section(QLatin1Char('/'), -1);
    };
    const int c = nameOf(a).compare(nameOf(b), Qt::CaseInsensitive);
    return c != 0 ? c < 0 : a < b;
}

void SharedFilesModel::setContent(const QList<SharedFolder> &roots, const QList<SharedFile> &files,
                                  const QList<UnsharedPath> &unshared, Show show)
{
    beginResetModel();
    m_files = files;
    m_grey.clear();
    m_show = show;
    m_folders.clear();
    m_rowOfDir.clear();
    m_rowOfId.clear();
    m_fileOfPath.clear();
    m_allOfDir.clear();
    m_roots.clear();
    m_offlineRoots.clear();
    m_total = 0;
    m_hashed = 0;
    m_inRoots.clear();
    for (const SharedFolder &r : roots)
        m_inRoots << qMakePair(r.path, r.offline);
    m_inUnshared = unshared;

    QStringList againFolders;
    m_libFiles = int(m_files.size());
    mergeUnshared(m_files, unshared, m_grey, againFolders);

    QHash<QString, int> tmp;
    auto folderFor = [&](const QString &key) -> Folder & {
        auto it = tmp.constFind(key);
        if (it != tmp.constEnd())
            return m_folders[it.value()];
        Folder f;
        f.key = key;
        f.display = displayDir(key);
        tmp.insert(key, int(m_folders.size()));
        m_folders.append(f);
        return m_folders.last();
    };
    // [hashview-618] Hashed / Waiting: a folder row only where such a file is (the shared roots too)
    const bool byHash = show == Show::Hashed || show == Show::Waiting;
    const bool showShared = show != Show::Unshared, showGrey = show == Show::All || show == Show::Unshared;
    if (showShared && !byHash) {
        for (const SharedFolder &r : roots) {
            const QString k = dirKey(r.path);
            m_roots << k;
            folderFor(k).root = true;
            folderFor(k).offline = r.offline;   // [iss-47] B6
        }
        for (const QString &k : std::as_const(againFolders))
            folderFor(k);
    } else {
        for (const SharedFolder &r : roots) {
            m_roots << dirKey(r.path);
            if (r.offline)
                m_offlineRoots.insert(m_roots.constLast());
        }
    }
    // the counts are of every shared file, whatever is shown
    for (int i = 0; i < m_files.size(); ++i) {
        const SharedFile &f = m_files.at(i);
        m_total += f.size;
        if (f.hashed)
            ++m_hashed;
        if (!showShared)
            continue;
        m_fileOfPath.insert(f.path, i);
        const QString dir = parentKey(f.path);
        if (byHash) {
            m_allOfDir[dir] << i;
            if (!listed(f))
                continue;
            folderFor(dir).kids << i;
            continue;
        }
        Folder &fo = folderFor(dir);
        fo.files << i;
        fo.kids << i;
        fo.bytes += f.size;
    }
    if (byHash) {   // a folder row's counts (its tool tip) are of all its shared files
        for (Folder &fo : m_folders) {
            fo.files = m_allOfDir.value(fo.key);
            for (int i : std::as_const(fo.files))
                fo.bytes += m_files.at(i).size;
        }
    }
    if (showGrey) {
        for (int g = 0; g < m_grey.size(); ++g) {
            const UnsharedPath &u = m_grey.at(g);
            if (u.folder) {
                Folder &fo = folderFor(dirKey(u.path));
                if (fo.grey < 0)
                    fo.grey = g;
            } else {
                folderFor(parentKey(u.path)).kids << (-1 - g);
            }
            m_fileOfPath.insert(u.path, -1 - g);
        }
        if (!showShared) {   // the folders of the greyed rows tell their shared files (tool tip), not shown
            tmp.clear();
            for (int i = 0; i < m_folders.size(); ++i)
                tmp.insert(m_folders.at(i).key, i);
            for (int i = 0; i < m_files.size(); ++i)
                if (const auto it = tmp.constFind(parentKey(m_files.at(i).path)); it != tmp.constEnd()) {
                    m_folders[it.value()].files << i;
                    m_folders[it.value()].bytes += m_files.at(i).size;
                }
        }
    }
    for (Folder &fo : m_folders) {   // a folder that has shared files is a shared folder row (not greyed)
        if (!fo.files.isEmpty() || fo.root)
            fo.grey = -1;
        if (!showShared || byHash)
            fo.root = m_roots.contains(fo.key);
        if (byHash)
            fo.offline = m_offlineRoots.contains(fo.key);
    }
    // folders sorted by path (case-insensitive), files by name inside each folder
    std::sort(m_folders.begin(), m_folders.end(), [](const Folder &a, const Folder &b) { return folderLess(a.key, b.key); });
    for (Folder &fo : m_folders)
        std::sort(fo.kids.begin(), fo.kids.end(), [this](int a, int b) { return kidLess(a, b); });
    m_rowOfId.reserve(m_folders.size());
    for (int i = 0; i < m_folders.size(); ++i) {
        m_folders[i].id = i;
        m_rowOfId << i;
        m_rowOfDir.insert(m_folders.at(i).key, i);
    }
    // [pubview] answers of files that are gone are dropped; a fetch for sorting starts again on the new list
    for (auto it = m_pubFiles.begin(); it != m_pubFiles.end();)
        it = m_fileOfPath.value(it.key(), -1) >= 0 ? std::next(it) : m_pubFiles.erase(it);
    for (auto it = m_pubFolders.begin(); it != m_pubFolders.end();)
        it = m_rowOfDir.contains(it.key()) ? std::next(it) : m_pubFolders.erase(it);
    if (m_sortNext >= 0)
        m_sortNext = 0;
    m_hashingFile = findHashing();
    endResetModel();
}

// ------------------------------------------------------------------------------------ [hashview-618] in place

bool SharedFilesModel::updateFiles(const QList<SharedFolder> &roots, const QList<SharedFile> &files,
                                   const QList<UnsharedPath> &unshared, Show show, int *changedFiles)
{
    if (changedFiles)
        *changedFiles = 0;
    if (show != m_show || roots.size() != m_inRoots.size() || unshared.size() != m_inUnshared.size())
        return false;
    for (int i = 0; i < roots.size(); ++i)
        if (roots.at(i).path != m_inRoots.at(i).first || roots.at(i).offline != m_inRoots.at(i).second)
            return false;
    for (int i = 0; i < unshared.size(); ++i)
        if (!sameUnshared(unshared.at(i), m_inUnshared.at(i)))
            return false;
    // the same files: the files shared again and not listed yet (the same greyed list) are the same as before, after them
    if (files.size() != m_libFiles)
        return false;
    QList<SharedFile> next = files;   // (shared with the library's copy: never written)
    if (m_files.size() > m_libFiles)
        next.append(m_files.mid(m_libFiles));
    QList<int> changed;
    for (int i = 0; i < next.size(); ++i) {
        const SharedFile &a = m_files.at(i), &b = next.at(i);
        if (!sameText(a.path, b.path) || !sameText(a.name, b.name))
            return false;   // another file, or renamed: its place in the order changes
        if (!sameRow(a, b))
            changed << i;
    }
    if (changedFiles)
        *changedFiles = int(changed.size());
    // from here on the records are the new ones (the fields no row shows too: hashes, uploads, requests)
    const QList<SharedFile> old = std::exchange(m_files, std::move(next));
    if (changed.isEmpty())
        return true;
    m_total = 0;
    m_hashed = 0;
    for (const SharedFile &f : std::as_const(m_files)) {
        m_total += f.size;
        if (f.hashed)
            ++m_hashed;
    }
    // what moves, per folder: a view lays out all its rows again after each removal or insertion it is told of, so the
    // rows that go or come next to each other are told of at once (the library reads a folder's files one after another)
    QHash<int, QList<int>> gone;          // folder row -> the places of its rows that go
    QHash<QString, QList<int>> come;      // folder key -> the files that come
    QList<int> redraw;
    for (int i : std::as_const(changed)) {
        const SharedFile &o = old.at(i), &f = m_files.at(i);
        m_pubFiles.remove(f.path);   // its networks' answers asked again (hashed: no longer waiting)
        const QString dir = parentKey(f.path);
        const int r = m_rowOfDir.value(dir, -1);
        if (r >= 0 && m_folders.at(r).files.contains(i))   // (a folder row's tool tip)
            m_folders[r].bytes += f.size - o.size;
        if (m_show == Show::Unshared)
            continue;   // no shared file is a row
        const bool was = listed(o), now = listed(f);
        if (was && !now) {
            if (const int pos = r < 0 ? -1 : int(m_folders.at(r).kids.indexOf(i)); pos >= 0)
                gone[r] << pos;
        } else if (!was && now) {
            come[dir] << i;
        } else if (now) {
            redraw << i;
        }
    }
    const bool byHash = m_show == Show::Hashed || m_show == Show::Waiting;
    QList<int> rows = gone.keys();
    std::sort(rows.begin(), rows.end(), std::greater<int>());   // from the bottom: the rows above keep their places
    for (int r : std::as_const(rows)) {
        QList<int> pos = gone.value(r);
        std::sort(pos.begin(), pos.end());
        Folder &fo = m_folders[r];
        if (byHash && pos.size() == fo.kids.size() && fo.grey < 0 && !come.contains(fo.key)) {
            // its last such files: the folder's row goes with them
            const QString key = fo.key;
            beginRemoveRows(QModelIndex(), r, r);
            m_rowOfId[fo.id] = -1;
            m_rowOfDir.remove(key);
            m_pubFolders.remove(key);
            m_folders.removeAt(r);
            renumberFrom(r);
            endRemoveRows();
            continue;
        }
        for (int k = int(pos.size()) - 1; k >= 0;) {   // runs of neighbours, from the last
            const int last = pos.at(k);
            int first = last;
            while (k > 0 && pos.at(k - 1) == first - 1)
                first = pos.at(--k);
            --k;
            beginRemoveRows(index(r, 0), first, last);
            fo.kids.erase(fo.kids.begin() + first, fo.kids.begin() + last + 1);
            endRemoveRows();
        }
    }
    QStringList dirs = come.keys();
    std::sort(dirs.begin(), dirs.end(), folderLess);
    auto less = [this](int a, int b) { return kidLess(a, b); };
    for (const QString &dir : std::as_const(dirs)) {
        QList<int> add = come.value(dir);
        std::sort(add.begin(), add.end(), less);
        const int r = m_rowOfDir.value(dir, -1);
        if (r < 0) {   // its folder's first such files: the folder's row comes with them (only under Hashed / Waiting)
            Folder fo;
            fo.id = int(m_rowOfId.size());
            fo.key = dir;
            fo.display = displayDir(dir);
            fo.root = m_roots.contains(dir);
            fo.offline = m_offlineRoots.contains(dir);
            fo.files = m_allOfDir.value(dir);
            for (int i : std::as_const(fo.files))
                fo.bytes += m_files.at(i).size;
            fo.kids = add;
            const int at = int(std::lower_bound(m_folders.begin(), m_folders.end(), dir,
                                                [](const Folder &x, const QString &k) { return folderLess(x.key, k); }) - m_folders.begin());
            beginInsertRows(QModelIndex(), at, at);
            m_folders.insert(at, fo);
            m_rowOfId << at;
            renumberFrom(at);
            endInsertRows();
            continue;
        }
        Folder &fo = m_folders[r];
        const bool wasEmpty = fo.kids.isEmpty();
        int from = 0;
        for (int a = 0; a < add.size();) {   // runs that go between the same two rows
            const int pos = int(std::lower_bound(fo.kids.begin() + from, fo.kids.end(), add.at(a), less) - fo.kids.begin());
            int b = a + 1;
            while (b < add.size() && (pos >= fo.kids.size() || kidLess(add.at(b), fo.kids.at(pos))))
                ++b;
            beginInsertRows(index(r, 0), pos, pos + (b - a) - 1);
            for (int k = a; k < b; ++k)
                fo.kids.insert(pos + (k - a), add.at(k));
            endInsertRows();
            from = pos + (b - a);
            a = b;
        }
        if (wasEmpty)
            emit dataChanged(index(r, 0), index(r, ColumnCount - 1));   // (its expander)
    }
    for (int i : std::as_const(redraw))
        fileChanged(i);
    if (m_hashingFile < 0 && !m_hashingName.isEmpty())
        setHashingNow(m_hashingName);   // (a name that more than one file waited under may be one file's now)
    return true;
}

void SharedFilesModel::renumberFrom(int row)
{
    for (int r = row; r < m_folders.size(); ++r) {
        m_rowOfId[m_folders.at(r).id] = r;
        m_rowOfDir.insert(m_folders.at(r).key, r);
    }
}

void SharedFilesModel::fileChanged(int fi)
{
    const QModelIndex i = fileIndex(m_files.at(fi).path);
    if (!i.isValid())
        return;
    emit dataChanged(i, i.siblingAtColumn(ColumnCount - 1));
    const QModelIndex folder = i.parent();
    emit dataChanged(folder, folder);   // (its tool tip: the size)
}

int SharedFilesModel::findHashing() const
{
    if (m_hashingName.isEmpty())
        return -1;
    if (const int fi = m_fileOfPath.value(m_hashingName, -1); fi >= 0)   // a path, spelled as the list spells it
        return fi < m_files.size() && !m_files.at(fi).hashed ? fi : -1;
    if (m_hashingName.contains(QLatin1Char('/')))
        return -1;   // a path the list does not have
    const QString name = m_hashingName.normalized(QString::NormalizationForm_C);   // (the list's names are NFC)
    int found = -1;
    for (int i = 0; i < m_files.size(); ++i) {
        const SharedFile &f = m_files.at(i);
        if (f.hashed || f.name != name)
            continue;
        if (found >= 0)
            return -1;   // two files waiting under that name: which one is read is not known
        found = i;
    }
    return found;
}

void SharedFilesModel::setHashingNow(const QString &file)
{
    const int was = m_hashingFile;
    m_hashingName = file;
    m_hashingFile = findHashing();
    if (was == m_hashingFile)
        return;
    for (int fi : {was, m_hashingFile}) {
        if (fi < 0 || fi >= m_files.size())
            continue;
        const QModelIndex i = fileIndex(m_files.at(fi).path);
        if (i.isValid())
            emit dataChanged(i.siblingAtColumn(Published), i.siblingAtColumn(Published));
    }
}

bool SharedFilesModel::isHashingNow(const QModelIndex &i) const
{
    if (!i.isValid() || i.internalId() == 0 || m_hashingFile < 0)
        return false;
    const int kid = folderOf(i).kids.value(i.row(), -1);
    return kid == m_hashingFile && !m_files.at(kid).hashed;
}

QModelIndex SharedFilesModel::index(int row, int column, const QModelIndex &parent) const
{
    if (column < 0 || column >= ColumnCount || row < 0)
        return {};
    if (!parent.isValid())
        return row < m_folders.size() ? createIndex(row, column, quintptr(0)) : QModelIndex();
    if (parent.internalId() != 0 || parent.row() < 0 || parent.row() >= m_folders.size())
        return {};
    if (row >= m_folders.at(parent.row()).kids.size())
        return {};
    return createIndex(row, column, quintptr(m_folders.at(parent.row()).id + 1));   // [hashview-618] by its id
}

QModelIndex SharedFilesModel::parent(const QModelIndex &child) const
{
    if (!child.isValid() || child.internalId() == 0)
        return {};
    const int r = m_rowOfId.value(int(child.internalId() - 1), -1);   // [hashview-618] -1: its folder row went
    return r < 0 ? QModelIndex() : createIndex(r, 0, quintptr(0));
}

int SharedFilesModel::rowCount(const QModelIndex &parent) const
{
    if (!parent.isValid())
        return int(m_folders.size());
    if (parent.internalId() != 0 || parent.column() != 0)
        return 0;
    return int(m_folders.at(parent.row()).kids.size());
}

int SharedFilesModel::columnCount(const QModelIndex &) const
{
    return ColumnCount;
}

bool SharedFilesModel::hasChildren(const QModelIndex &parent) const
{
    if (!parent.isValid())
        return !m_folders.isEmpty();
    if (parent.internalId() != 0)
        return false;
    return !m_folders.at(parent.row()).kids.isEmpty();
}

QVariant SharedFilesModel::headerData(int section, Qt::Orientation o, int role) const
{
    if (o != Qt::Horizontal)
        return {};
    if (role == Qt::DisplayRole) {
        switch (section) {
        case Path: return tr("File Path");
        case Size: return tr("Size");
        case Bitrate: return tr("Bitrate");
        case Time: return tr("Time");
        case Freq: return tr("Freq");
        case Published: return PublishTexts::columnTitle();   // [pubview]
        }
    }
    if (role == Qt::ToolTipRole && section == Published)
        return PublishTexts::columnTip();
    if (role == Qt::TextAlignmentRole)
        return int((section == Path ? Qt::AlignLeft : Qt::AlignRight) | Qt::AlignVCenter);
    return {};
}

QVariant SharedFilesModel::data(const QModelIndex &idx, int role) const
{
    if (!idx.isValid())
        return {};
    const int col = idx.column();
    if (const UnsharedPath *u = greyAt(idx))   // [unshared-617]
        return greyData(*u, idx.internalId() == 0, col, role);
    if (col == Published) {   // [pubview]
        if (idx.internalId() == 0)
            return publishData(m_folders.at(idx.row()).key, true, role);
        const Folder &fo = folderOf(idx);
        const int kid = fo.kids.at(idx.row());
        const SharedFile &f = m_files.at(kid);
        if (role == Qt::ForegroundRole)
            return f.hashed ? color(keys::colors::ListText) : color(ckeys::ListInactive);
        // [hashview-618] the file being read now: "Hashing" where the grey names of the networks it waits for are
        if (kid == m_hashingFile && !f.hashed && (role == Qt::DisplayRole || role == SegmentsRole)) {
            const QString t = QObject::tr("Hashing");   // (the text of Settings > Hashing, translated)
            if (role == Qt::DisplayRole)
                return t;
            QList<Segment> segs;
            segs << Segment{t, color(ckeys::ListInactive), QString()};
            return makeSegments(segs);
        }
        return publishData(f.path, false, role);
    }
    if (idx.internalId() == 0) {
        const Folder &fo = m_folders.at(idx.row());
        switch (role) {
        case Qt::DisplayRole: {
            if (col != Path)
                return QVariant();
            const QString shown = fo.offline ? tr("%1 (not available)").arg(fo.display) : fo.display;   // [iss-47] B6
            return m_netText ? m_netText(fo.key, shown) : shown;   // [net-611] "(not on Soulseek)"
        }
        case Qt::DecorationRole:
            return col == Path ? QVariant(iconPixmap(IconId::Folder)) : QVariant();
        case Qt::ForegroundRole:
            return color(keys::colors::ListText);
        case Qt::ToolTipRole:
            if (col != Path)
                return QVariant();
        {
            QString tip;
            if (fo.offline)   // [iss-47] B6
                tip = tr("Not available now: its files are not offered until the folder is back, and nothing of them is lost.");
            else   // [qa-2] "%n file(s)" showed literally as "3 file(s)" (no translator loaded)
                tip = tr("%1 file(s), %2", nullptr, int(fo.files.size())).arg(fmt::number(fo.files.size()))
                          .arg(fmt::exactSizes() ? fmt::exactBytes(fo.bytes) : fmt::size(fo.bytes));
            if (const QString nets = m_netTip ? m_netTip(fo.key) : QString(); !nets.isEmpty())   // [net-611]
                tip += QLatin1Char('\n') + nets;
            return tip;
        }
        case SortRole:
            if (col == Size)
                return fo.bytes;
            return fo.key.toLower();
        case IdRole:
            return fo.key;
        case KindRole:
            return 0;
        }
        return {};
    }
    const Folder &fo = folderOf(idx);
    const SharedFile &f = m_files.at(fo.kids.at(idx.row()));
    switch (role) {
    case Qt::DisplayRole:
        switch (col) {
        case Path: return f.name;
        case Size: return fmt::size(f.size);
        case Bitrate: return fmt::bitrate(f.bitrateKbps);
        case Time: return fmt::duration(f.durationSec);
        case Freq: return fmt::frequency(f.sampleRateHz);
        }
        return {};
    case Qt::ForegroundRole:
        if (col == Bitrate && f.bitrateKbps > 0 && f.hashed)
            return search::bitrateColor(f.bitrateKbps);
        return f.hashed ? color(keys::colors::ListText) : color(ckeys::ListInactive);
    case Qt::TextAlignmentRole:
        return int((col == Path ? Qt::AlignLeft : Qt::AlignRight) | Qt::AlignVCenter);
    case Qt::ToolTipRole:
        return col == Path ? QVariant(mx::ui::oneLine(QDir::toNativeSeparators(f.path))) : QVariant();   // [iss-13] one line
    case SortRole:
        switch (col) {
        case Path: return f.name.toLower();
        case Size: return f.size;
        case Bitrate: return f.bitrateKbps;
        case Time: return f.durationSec;
        case Freq: return f.sampleRateHz;
        }
        return {};
    case IdRole:
        return f.path;
    case KindRole:
        return 1;
    }
    return {};
}

void SharedFilesModel::netMarksChanged()
{
    if (!m_folders.isEmpty())
        emit dataChanged(index(0, Path), index(int(m_folders.size()) - 1, Path), {Qt::DisplayRole, Qt::ToolTipRole});
}

QString SharedFilesModel::folderKey(const QModelIndex &i) const
{
    if (!i.isValid())
        return {};
    if (i.internalId() == 0)
        return m_folders.at(i.row()).key;
    return folderOf(i).key;
}

bool SharedFilesModel::isSharedRoot(const QModelIndex &i) const
{
    return isFolderRow(i) && m_folders.at(i.row()).root;
}

const SharedFile *SharedFilesModel::fileAt(const QModelIndex &i) const
{
    if (!i.isValid() || i.internalId() == 0)
        return nullptr;
    const Folder &fo = folderOf(i);
    const int kid = fo.kids.at(i.row());
    return kid >= 0 ? &m_files.at(kid) : nullptr;   // [unshared-617] a greyed row has no shared file
}

const UnsharedPath *SharedFilesModel::greyAt(const QModelIndex &i) const
{
    if (!i.isValid())
        return nullptr;
    if (i.internalId() == 0) {
        const int g = m_folders.at(i.row()).grey;
        return g >= 0 ? &m_grey.at(g) : nullptr;
    }
    const int kid = folderOf(i).kids.at(i.row());
    return kid < 0 ? &m_grey.at(-1 - kid) : nullptr;
}

bool SharedFilesModel::isUnsharedRow(const QModelIndex &i) const
{
    return greyAt(i) != nullptr;
}

QString SharedFilesModel::unsharedPath(const QModelIndex &i) const
{
    const UnsharedPath *u = greyAt(i);
    return u ? u->path : QString();
}

// [unshared-617] a greyed row: the list's inactive colour (each theme sets it for its list), slanted so that it is not
// taken for a file waiting for its hashes (also grey); name and size, nothing that needs the file's hashes
QVariant SharedFilesModel::greyData(const UnsharedPath &u, bool folderRow, int col, int role) const
{
    switch (role) {
    case Qt::DisplayRole:
        if (col != Path)
            return col == Size && !folderRow && u.size >= 0 ? QVariant(fmt::size(u.size)) : QVariant(QString());
        return folderRow ? displayDir(dirKey(u.path))
                         : QDir::fromNativeSeparators(u.path).section(QLatin1Char('/'), -1).normalized(QString::NormalizationForm_C);
    case Qt::DecorationRole:
        return folderRow && col == Path ? QVariant(iconPixmap(IconId::Folder)) : QVariant();
    case Qt::ForegroundRole:
        return color(ckeys::ListInactive);
    case Qt::FontRole: {
        QFont f = dynamicFont();
        f.setItalic(true);
        return f;
    }
    case Qt::TextAlignmentRole:
        return int((col == Path ? Qt::AlignLeft : Qt::AlignRight) | Qt::AlignVCenter);
    case Qt::ToolTipRole:
        if (col != Path)
            return QVariant();
        //: [unshared-617] Shared Files, tool tip of a greyed folder row: a sub folder the user stopped sharing (Un-share Folder)
        if (folderRow)
            return tr("Not shared: other users do not see this folder or anything in it");
        //: [unshared-617] Shared Files, tool tip of a greyed file row (below the file's path): a file the user stopped sharing
        return mx::ui::oneLine(QDir::toNativeSeparators(u.path)) + QLatin1Char('\n') + tr("Not shared: other users do not see this file");
    case SortRole:   // the same kinds of values as the shared rows: the order stays strict and weak
        switch (col) {
        case Path: return folderRow ? dirKey(u.path).toLower()
                                    : QDir::fromNativeSeparators(u.path).section(QLatin1Char('/'), -1).toLower();
        case Size: return folderRow ? qint64(0) : qMax<qint64>(-1, u.size);
        case Published: return qint64(-1);
        default: return -1;
        }
    case IdRole:
        return folderRow ? dirKey(u.path) : u.path;
    case KindRole:
        return folderRow ? 0 : 1;
    }
    return {};
}

QModelIndex SharedFilesModel::folderIndex(const QString &key) const
{
    const int r = m_rowOfDir.value(dirKey(key), -1);
    return r < 0 ? QModelIndex() : index(r, 0);
}

QModelIndex SharedFilesModel::fileIndex(const QString &path) const
{
    const auto it = m_fileOfPath.constFind(path);   // [unshared-617] < 0: a greyed file
    if (it == m_fileOfPath.cend())
        return {};
    const int fi = it.value();
    const int r = m_rowOfDir.value(parentKey(path), -1);
    if (r < 0)
        return {};
    const int pos = int(m_folders.at(r).kids.indexOf(fi));
    return pos < 0 ? QModelIndex() : index(pos, 0, index(r, 0));
}

QString SharedFilesModel::rootOf(const QString &key) const
{
    QString best;
    for (const QString &r : m_roots) {
        if (key == r || key.startsWith(r.endsWith(QLatin1Char('/')) ? r : r + QLatin1Char('/')))
            if (r.size() > best.size())
                best = r;
    }
    return best;
}

QStringList SharedFilesModel::filesInFolder(const QString &key) const
{
    QStringList l;
    const int r = m_rowOfDir.value(dirKey(key), -1);
    if (r < 0)
        return l;
    for (int fi : m_folders.at(r).files)
        l << m_files.at(fi).path;
    return l;
}

// ------------------------------------------------------------------------------------ [pubview] Published

void SharedFilesModel::setPublishSource(FileSource file, FolderSource folder)
{
    m_pubFile = std::move(file);
    m_pubFolder = std::move(folder);
    m_pubFiles.clear();
    m_pubFolders.clear();
}

QList<PublishInfo> SharedFilesModel::publishOf(const QString &path) const
{
    if (!m_pubFile)
        return {};
    const qint64 now = m_clock.elapsed();
    PubFile &e = m_pubFiles[path];
    if (e.at <= 0 || now - e.at >= kPublishFreshMs) {
        ++m_pubCalls;
        e.infos = m_pubFile(path);
        e.at = qMax<qint64>(1, now);
    }
    return e.infos;
}

QList<PublishTotals> SharedFilesModel::publishOfFolder(const QString &key) const
{
    if (!m_pubFolder)
        return {};
    const qint64 now = m_clock.elapsed();
    PubFolder &e = m_pubFolders[key];
    if (e.at <= 0 || now - e.at >= kPublishFreshMs) {
        ++m_folderCalls;
        e.totals = m_pubFolder(key);
        e.at = qMax<qint64>(1, now);
    }
    return e.totals;
}

void SharedFilesModel::folderTotalsReady(const QString &folder)
{
    const QString key = dirKey(folder);
    const int r = m_rowOfDir.value(key, -1);
    if (r < 0)
        return;
    m_pubFolders.remove(key);   // asked again when drawn: the new count
    const QModelIndex i = index(r, Published);
    emit dataChanged(i, i);
}

namespace {
// [pubview] the column's short network names (the tool tip and the window say the whole names)
QString compactLabel(Net n)
{
    if (n == Net::Gnutella || n == Net::Overlay || n == Net::Soulseek)
        return netShortName(n);   // "Gnut", "MX", "Slsk"
    return search::netLabel(n);
}

int score(const QList<PublishInfo> &l)
{
    int s = 0;
    for (const PublishInfo &i : l)
        s += PublishTexts::weight(i.state);
    return s;
}
} // namespace

QVariant SharedFilesModel::publishData(const QString &key, bool folder, int role) const
{
    if (role == SortRole) {   // the cached answers only: sorting never asks (prepareSort fetched them)
        if (!folder) {
            const auto it = m_pubFiles.constFind(key);
            return it == m_pubFiles.constEnd() ? -1 : score(it->infos);
        }
        const auto fit = m_rowOfDir.constFind(key);
        if (fit == m_rowOfDir.constEnd())
            return -1;
        qint64 sum = 0, n = 0;   // the folder's own files, on average
        for (int fi : m_folders.at(*fit).files) {
            const auto it = m_pubFiles.constFind(m_files.at(fi).path);
            if (it != m_pubFiles.constEnd()) {
                sum += score(it->infos);
                ++n;
            }
        }
        return n > 0 ? qint64(sum * 1000 / n) : qint64(-1);
    }
    if (role != Qt::DisplayRole && role != SegmentsRole && role != Qt::ToolTipRole)
        return {};
    if (!folder) {
        const QList<PublishInfo> l = publishOf(key);
        if (role == Qt::ToolTipRole)
            return PublishTexts::fileTip(l);
        QList<Segment> segs;
        QString plain;
        // [pubview] part 4: a network where others can find the file is its name only; a mark, and the name in the
        // mark's colour, only where the file waits, is kept out or is not known; waiting for the file's hashes (it
        // passes by itself) is the name in grey without a mark
        for (const PublishInfo &i : l) {
            if (PublishTexts::networkWide(i))
                continue;
            const QString label = compactLabel(i.net);
            QString mark;
            QColor labelColor;   // invalid: the list's colour
            if (i.state == PublishState::Waiting && i.reason == PublishReason::NotHashed) {
                labelColor = color(ckeys::ListInactive);
            } else if (!PublishTexts::published(i.state)) {
                mark = PublishTexts::mark(i.state);
                labelColor = PublishTexts::markColor(i.state);
            }
            segs << Segment{(segs.isEmpty() ? QString() : QStringLiteral(" ")) + label, labelColor, QString()};
            if (!mark.isEmpty())
                segs << Segment{mark, labelColor, QString()};
            plain += (plain.isEmpty() ? QString() : QStringLiteral(" ")) + label + mark;
        }
        return role == SegmentsRole ? makeSegments(segs) : QVariant(plain);
    }
    const QList<PublishTotals> l = publishOfFolder(key);
    if (role == Qt::ToolTipRole)
        return PublishTexts::folderTip(l);
    QList<Segment> segs;
    QString plain;
    for (const PublishTotals &t : l) {
        if (t.files <= 0 || t.count(PublishState::Off) == t.files)
            continue;   // off or not connected for every file: the tool tip says it
        // [pubview] part 4: the files waiting for their hashes left out (that passes by itself): every other file
        // published there: the name only; some: the name and the "partly" mark; none: the mark of the state most
        // files are in, the name in its colour; nothing but files waiting for their hashes: the name in grey
        int published = 0;
        for (int s = 0; s < kPublishStates; ++s)
            if (PublishTexts::published(PublishState(s)))
                published += t.byState[s];
        QString m;
        QColor labelColor, c;   // invalid: the list's colour
        if (t.notHashed >= t.files) {
            labelColor = color(ckeys::ListInactive);
        } else if (published >= t.files - t.notHashed) {
        } else if (published > 0) {
            m = PublishTexts::partlyMark();
        } else {
            int most = -1, mostCount = 0;
            for (int s = 0; s < kPublishStates; ++s) {
                const int n = t.byState[s] - (PublishState(s) == PublishState::Waiting ? t.notHashed : 0);
                if (n > mostCount) {
                    most = s;
                    mostCount = n;
                }
            }
            if (most < 0) {
                labelColor = color(ckeys::ListInactive);
            } else {
                m = PublishTexts::mark(PublishState(most));
                labelColor = c = PublishTexts::markColor(PublishState(most));
            }
        }
        const QString label = compactLabel(t.net);
        segs << Segment{(segs.isEmpty() ? QString() : QStringLiteral(" ")) + label, labelColor, QString()};
        if (!m.isEmpty())
            segs << Segment{m, c, QString()};
        plain += (plain.isEmpty() ? QString() : QStringLiteral(" ")) + label + m;
    }
    return role == SegmentsRole ? makeSegments(segs) : QVariant(plain);
}

void SharedFilesModel::prepareSort(std::function<void()> done)
{
    m_sortDone = std::move(done);
    if (m_sortNext >= 0)
        return;   // the steps run already
    m_sortNext = 0;
    QTimer::singleShot(0, this, &SharedFilesModel::sortStep);
}

void SharedFilesModel::sortStep()
{
    if (m_sortNext < 0)
        return;
    const int end = qMin(int(m_files.size()), m_sortNext + kPublishStep);
    int asked = 0;
    for (int i = m_sortNext; i < end; ++i) {
        const auto it = m_pubFiles.constFind(m_files.at(i).path);
        if (it != m_pubFiles.constEnd() && m_clock.elapsed() - it->at < kPublishFreshMs)
            continue;
        publishOf(m_files.at(i).path);
        ++asked;
    }
    m_largestStep = qMax(m_largestStep, asked);
    m_sortNext = end;
    if (m_sortNext < m_files.size()) {
        QTimer::singleShot(0, this, &SharedFilesModel::sortStep);
        return;
    }
    m_sortNext = -1;
    if (const std::function<void()> done = std::exchange(m_sortDone, {}))
        done();
}

// ------------------------------------------------------------------------------------ SharedProxy

SharedProxy::SharedProxy(QObject *parent) : QSortFilterProxyModel(parent)
{
    setSortRole(SortRole);
    setDynamicSortFilter(false);
}

bool SharedProxy::lessThan(const QModelIndex &a, const QModelIndex &b) const
{
    const QVariant va = a.data(SortRole), vb = b.data(SortRole);
    if (va.typeId() == QMetaType::QString || vb.typeId() == QMetaType::QString)
        return va.toString() < vb.toString();
    return va.toLongLong() < vb.toLongLong();
}

} // namespace mx::ui
