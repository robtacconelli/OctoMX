// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/hash_keep.h"

#include <QtCore/QFileInfo>
#include <QtCore/QHash>

#include <algorithm>

namespace mx::hashkeep {

namespace {

qint64 floorTo(qint64 ms, qint64 unit)
{
    const qint64 r = ms % unit;
    return r < 0 ? ms - r - unit : ms - r;
}

QString rootOf(const QString &path, const QStringList &roots)
{
    QString best;
    for (const QString &r : roots) {
        if (r.size() <= best.size()) continue;
        const QString d = r.endsWith(QLatin1Char('/')) ? r : r + QLatin1Char('/');
        if (path.startsWith(d)) best = r;
    }
    return best;
}

QString relativeTo(const QString &path, const QString &root)
{
    if (root.isEmpty()) return QString();
    return path.mid(root.size() + (root.endsWith(QLatin1Char('/')) ? 0 : 1));
}

QString parentName(const QString &path)
{
    return QFileInfo(QFileInfo(path).path()).fileName();
}

} // namespace

Verdict verdict(const Known &k, const Seen &s, qint64 nowMs, qint64 stillMs)
{
    if (s.size != k.size) return Verdict::Rehash;
    if (s.mtimeMs == k.mtimeMs) return Verdict::Same;
    const qint64 age = nowMs - s.mtimeMs;
    if (age >= 0 && age < stillMs) return Verdict::StillChanging;
    return Verdict::TimeDiffers;
}

qint64 Transform::apply(qint64 ms) const
{
    const qint64 v = ms + steps * kStepMs;
    if (unitMs <= 0) return v;
    const qint64 down = floorTo(v, unitMs);
    return up && down != v ? down + unitMs : down;
}

QList<Transform> transformsOf(qint64 oldMs, qint64 newMs)
{
    QList<Transform> out;
    if (oldMs == newMs) return out;
    const qint64 d = newMs - oldMs;
    const qint64 k0 = (d >= 0 ? d + kStepMs / 2 : d - kStepMs / 2) / kStepMs;
    for (qint64 k = k0 - 1; k <= k0 + 1; ++k) {
        if (qAbs(k) > kMaxSteps || qAbs(d - k * kStepMs) >= 2000) continue;   // a cut moves a time by less than 2 s
        for (int unit : {0, 1000, 2000})
            for (bool up : {false, true}) {
                if (unit == 0 && up) continue;
                const Transform t{int(k), unit, up};
                if (t.any() && t.apply(oldMs) == newMs) out << t;
            }
    }
    return out;
}

Quorum settleFolder(const QList<QPair<qint64, qint64>> &times)
{
    Quorum q;
    q.files = int(times.size());
    int kept = 0;
    QList<QPair<Transform, int>> seen;   // each transformation, and the changed files that show it
    for (const auto &t : times) {
        if (t.first == t.second) {
            ++kept;
            continue;
        }
        for (const Transform &x : transformsOf(t.first, t.second)) {
            auto it = std::find_if(seen.begin(), seen.end(), [&x](const QPair<Transform, int> &s) { return s.first == x; });
            if (it == seen.end()) seen << qMakePair(x, 1);
            else ++it->second;
        }
    }
    q.kept = kept;
    q.others = q.files - kept;
    if (seen.isEmpty()) return q;
    // the one most files show first; then the smaller step, the finer unit, a cut down before a rounding up
    std::sort(seen.begin(), seen.end(), [](const QPair<Transform, int> &a, const QPair<Transform, int> &b) {
        if (a.second != b.second) return a.second > b.second;
        if (qAbs(a.first.steps) != qAbs(b.first.steps)) return qAbs(a.first.steps) < qAbs(b.first.steps);
        if (a.first.steps != b.first.steps) return a.first.steps > b.first.steps;
        if (a.first.unitMs != b.first.unitMs) return a.first.unitMs < b.first.unitMs;
        return !a.first.up && b.first.up;
    });
    for (int i = 0; i < seen.size(); ++i) {
        const Transform &t = seen.at(i).first;
        const int showed = seen.at(i).second;
        const int others = q.files - kept - showed;
        bool ok = showed >= kQuorum && others * 100 <= kOthersPercent * q.files;
        for (const auto &x : times)   // (b)
            if (ok && x.first == x.second) ok = t.steps == 0 && t.apply(x.first) == x.first;
        if (i == 0 || ok) {
            q.t = t;
            q.showed = showed;
            q.others = others;
        }
        if (ok) {
            q.adopted = true;
            break;
        }
    }
    return q;
}

bool localTimeVolume(const Volume &v)
{
    // Windows reads a FAT time (local, no zone) with the UTC offset of the moment: by the volume's own type name.
    // exFAT: its times carry their UTC offset where the writer set it (no shift then): cannot tell. Linux, macOS: the
    // kernel's zone (sys_tz, the mount's tz or time_offset), not the offset this program sees: cannot tell
    static const char *const kinds[] = {"fat", "fat12", "fat16", "fat32"};
    if (v.remote || v.system != System::Windows) return false;
    for (const char *k : kinds)
        if (v.type.compare(QLatin1String(k), Qt::CaseInsensitive) == 0) return true;
    return false;
}

bool stableIdentity(const QString &identity)
{
    return identity.startsWith(QLatin1String("uuid:")) || identity.startsWith(QLatin1String("serial:"));
}

VolumeChange volumeChange(const Volume &before, const Volume &now)
{
    if (before.type.isEmpty() || now.type.isEmpty() || !stableIdentity(before.identity) || !stableIdentity(now.identity)
        || before.identity.section(QLatin1Char(':'), 0, 0) != now.identity.section(QLatin1Char(':'), 0, 0))
        return VolumeChange::Unknown;
    // [hashkeep-618] round 4: the hex of a serial or a UUID in either case (a serial was noted in lower case before
    // file_fate's volumeIdentityOf gave it, in upper case): the same volume
    const bool same = before.type == now.type && before.remote == now.remote
                      && before.identity.compare(now.identity, Qt::CaseInsensitive) == 0;
    return same ? VolumeChange::Same : VolumeChange::Changed;
}

bool offsetExplains(int steps, int nowS, int recordS)
{
    if (steps == 0 || recordS == kNoOffset) return false;
    // a FAT time is local time L; it is read as UTC = L - the offset of that moment: a time moves by minus the change
    return qint64(steps) * (kStepMs / 1000) == qint64(recordS) - nowS;
}

QList<Moved> matchMoved(const QList<Arrived> &arrived, const QList<Vanished> &vanished, const QStringList &roots,
                        qint64 nowMs, qint64 stillMs, const std::function<bool(const QString &)> &gone,
                        const std::function<bool(const QString &, const QString &)> &sameFile)
{
    QList<Moved> out(arrived.size());
    if (arrived.isEmpty() || vanished.isEmpty()) return out;
    // by size: the candidates of a file; by size and exact time: how many on each side (a rename needs one and one)
    QMultiHash<qint64, int> bySize;
    QHash<QPair<qint64, qint64>, int> vanishedAt, arrivedAt;
    for (int i = 0; i < vanished.size(); ++i) {
        bySize.insert(vanished.at(i).known.size, i);
        ++vanishedAt[qMakePair(vanished.at(i).known.size, vanished.at(i).known.mtimeMs)];
    }
    for (const Arrived &a : arrived) ++arrivedAt[qMakePair(a.size, a.mtimeMs)];
    QList<bool> used(vanished.size(), false);
    QHash<int, bool> goneSeen;   // asked once per record
    // first the files with the same time as a record (name, rename, identity), then name and size with another time
    for (const bool exactPass : {true, false}) {
        for (int ai = 0; ai < arrived.size(); ++ai) {
            if (out.at(ai).vanished >= 0) continue;
            const Arrived &a = arrived.at(ai);
            const auto range = bySize.equal_range(a.size);
            if (range.first == range.second) continue;
            const qint64 age = nowMs - a.mtimeMs;
            if (age >= 0 && age < stillMs) continue;   // still changing: a new file for now
            const QString name = QFileInfo(a.path).fileName();
            const QString rel = relativeTo(a.path, a.root.isEmpty() ? rootOf(a.path, roots) : a.root);
            const QString parent = parentName(a.path);
            const bool renameUnique = arrivedAt.value(qMakePair(a.size, a.mtimeMs)) == 1
                                      && vanishedAt.value(qMakePair(a.size, a.mtimeMs)) == 1;
            int best = -1, bestScore = -1, tied = 0;
            QList<int> cands;
            for (auto it = range.first; it != range.second; ++it) cands << it.value();
            std::sort(cands.begin(), cands.end());   // the order of the records (a hash's order is not stable)
            for (int vi : std::as_const(cands)) {
                if (used.at(vi)) continue;
                const Vanished &v = vanished.at(vi);
                const bool exact = v.known.mtimeMs == a.mtimeMs;
                if (exact != exactPass) continue;
                const bool sameName = QFileInfo(v.path).fileName() == name;
                if (!sameName && !(exact && renameUnique)) continue;
                if (!goneSeen.contains(vi)) goneSeen.insert(vi, gone(v.path));
                bool same = false;
                if (!goneSeen.value(vi)) {   // there still: only the very same file, with the same size and time
                    same = exact && sameFile && sameFile(v.path, a.path);
                    if (!same) continue;
                }
                int score = sameName ? 1 : 0;
                if (same) score += 8;
                if (!rel.isEmpty() && relativeTo(v.path, rootOf(v.path, roots)) == rel) score += 4;
                if (parentName(v.path) == parent) score += 2;
                if (score > bestScore) {
                    best = vi;
                    bestScore = score;
                    tied = 1;
                } else if (score == bestScore) {
                    ++tied;
                }
            }
            if (best < 0 || tied > 1) continue;   // two records that fit as well: neither
            used[best] = true;
            out[ai] = Moved{best, exactPass};
        }
    }
    return out;
}

void Counts::add(const Counts &o)
{
    shifted += o.shifted;
    cut += o.cut;
    moved += o.moved;
    reread += o.reread;
    changing += o.changing;
    folders += o.folders;
    refused += o.refused;
    showed += o.showed;
    kept += o.kept;
}

void Counts::add(const Quorum &q)
{
    if (q.files - q.kept == 0) return;   // no time changed there
    if (q.adopted) {
        ++folders;
    } else {
        ++refused;
        showed += q.showed;
        kept += q.kept;
    }
}

QString countsLine(const Counts &c)
{
    return QStringLiteral("hash cache: times taken as the system's: %1 by whole quarter hours, %2 cut to seconds; %3 moved; "
                          "%4 read again for their size or time; %5 still changing; shared folders whose times moved "
                          "together: %6 taken as the system's, %7 not (%8 files showed it, %9 kept their time)")
        .arg(QString::number(c.shifted), QString::number(c.cut), QString::number(c.moved), QString::number(c.reread),
             QString::number(c.changing), QString::number(c.folders), QString::number(c.refused), QString::number(c.showed),
             QString::number(c.kept));
}

QString quorumLine(const Quorum &q)
{
    const QString unit = q.t.unitMs == 0 ? QStringLiteral("none")
                         : QStringLiteral("%1 s %2").arg(QString::number(q.t.unitMs / 1000), q.t.up ? QStringLiteral("up") : QStringLiteral("down"));
    return QStringLiteral("hash cache: a shared folder of %1 hashed files: %2 moved by %3 quarter hours (cut: %4), %5 kept "
                          "their time, %6 changed otherwise; the volume: %7: %8")
        .arg(QString::number(q.files), QString::number(q.showed), QString::number(q.t.steps), unit, QString::number(q.kept),
             QString::number(q.others), q.volume.isEmpty() ? QStringLiteral("not asked") : q.volume,
             q.adopted ? QStringLiteral("taken as the system's") : QStringLiteral("read again"));
}

const char *whyText(Why why)
{
    switch (why) {
    case Why::Size: return "its size changed";
    case Why::Time: return "its time changed";
    case Why::Changing: return "it is still being written";
    case Why::Shift: return "its folder's times moved by whole quarter hours";
    case Why::Cut: return "its folder's times were cut to whole or even seconds";
    case Why::None: break;
    }
    return "";
}

} // namespace mx::hashkeep
