#include "mx/data_guard.h"
#include "mx/disk_writer.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QLoggingCategory>
#include <QtCore/QMap>
#include <QtCore/QMutex>
#include <QtCore/QCoreApplication>
#include <QtCore/QTimer>

#include <utility>

Q_LOGGING_CATEGORY(lcGuard, "mx.guard")

namespace mx::dataguard {

namespace {

constexpr qint64 kQuietMs = 10 * 60 * 1000;
constexpr qint64 kKeepMs = 7LL * 24 * 3600 * 1000;
constexpr int kLinesKept = 30;
constexpr int kEntriesKept = 200;
constexpr int kLinesEach = 20;           // r2 lines of their own in a run; then one line a minute for the rest
constexpr qint64 kSummaryMs = 60 * 1000;
constexpr qint64 kWriteMs = 10 * 1000;   // r2 the counter file: at most one write in this time, and one at the close

struct Item {
    qint64 saidMs = 0;
    int since = 0;   // blocks since the last line
};

struct State {
    QMutex lock;
    QHash<QString, Item> items;   // network + id
    QStringList lines;            // this run's, the last kLinesKept
    QString file;
    QJsonArray entries;           // {t, net, kind}
    bool loaded = false;
    int linesSaid = 0;            // r2 lines of their own this run
    int more = 0;                 // blocks of items past kLinesEach not said yet
    QMap<QString, int> moreKinds;
    qint64 summaryMs = 0;         // the last line for those
    int runTotal = 0;             // items blocked this run, by kind
    QMap<QString, int> runKinds;
    bool dirty = false;           // the counter file is behind
    qint64 writeMs = 0;           // its last write
    bool timerArmed = false;
};

State &state()
{
    static State s;
    return s;
}

void loadLocked(State &s)
{
    if (s.loaded || s.file.isEmpty())
        return;
    s.loaded = true;
    QFile f(s.file);
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonObject o = QJsonDocument::fromJson(f.read(256 * 1024)).object();
    if (o.value(QStringLiteral("v")).toInt() == 1)
        s.entries = o.value(QStringLiteral("blocks")).toArray();
}

void pruneLocked(State &s, qint64 now)
{
    QJsonArray kept;
    for (const QJsonValue &v : std::as_const(s.entries)) {
        const qint64 t = qint64(v.toObject().value(QStringLiteral("t")).toDouble());
        if (t > now - kKeepMs && t <= now + kQuietMs)
            kept.append(v);
    }
    while (kept.size() > kEntriesKept)
        kept.removeFirst();
    s.entries = kept;
}

// r2 never written on the caller's thread (a block is seen on the window's thread): the content goes to the disk writer
// (mx/disk_writer.h, its own thread), at most once in kWriteMs; `path` empty: nothing to write now
QByteArray takeWriteLocked(State &s, qint64 now, bool force, QString *path)
{
    if (!s.dirty || s.file.isEmpty() || (!force && s.writeMs > 0 && now - s.writeMs < kWriteMs))
        return QByteArray();
    s.dirty = false;
    s.writeMs = now;
    *path = s.file;
    QJsonObject o;
    o.insert(QStringLiteral("v"), 1);
    o.insert(QStringLiteral("blocks"), s.entries);
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

QString kindsText(const QMap<QString, int> &kinds)
{
    QStringList k;
    for (auto it = kinds.cbegin(); it != kinds.cend(); ++it)
        k << it.key() + QStringLiteral(" x") + QString::number(it.value());
    return k.join(QStringLiteral(", "));
}

// the line for the items past kLinesEach, once a minute
QString takeSummaryLocked(State &s, qint64 now, bool force)
{
    if (s.more <= 0 || (!force && now - s.summaryMs < kSummaryMs))
        return QString();
    const QString line = QStringLiteral("blocked: ") + QString::number(s.more)
                         + QStringLiteral(" more blocks of data for something that is not in Transfers, kinds: ") + kindsText(s.moreKinds);
    s.more = 0;
    s.moreKinds.clear();
    s.summaryMs = now;
    return line;
}

void armLocked(State &s);

void tick()
{
    State &s = state();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QString path, summary;
    QByteArray data;
    {
        QMutexLocker l(&s.lock);
        s.timerArmed = false;
        data = takeWriteLocked(s, now, false, &path);
        summary = takeSummaryLocked(s, now, false);
        armLocked(s);
    }
    if (!path.isEmpty())
        diskwriter::replace(path, data, diskwriter::SyncBeforeReplace);
    if (!summary.isEmpty())
        qCWarning(lcGuard).noquote() << summary;
}

// what waits (a write, a summary) comes on the main thread's timer
void armLocked(State &s)
{
    if (s.timerArmed || (!s.dirty && s.more <= 0))
        return;
    QCoreApplication *app = QCoreApplication::instance();
    if (!app)
        return;
    s.timerArmed = true;
    QMetaObject::invokeMethod(app, [] {
        QTimer::singleShot(int(qMin(kWriteMs, kSummaryMs)) + 100, QCoreApplication::instance(), [] { tick(); });
    }, Qt::QueuedConnection);
}

} // namespace

bool blocked(const Block &b)
{
    State &s = state();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QString line, summary, path;
    QByteArray data;
    {
        QMutexLocker l(&s.lock);
        Item &it = s.items[b.network + QLatin1Char('/') + b.id];
        if (it.saidMs > 0 && now - it.saidMs < kQuietMs) {
            ++it.since;
            return false;
        }
        const int more = std::exchange(it.since, 0);
        it.saidMs = now;
        line = QStringLiteral("blocked: data for something that is not in Transfers: ") + b.network + QStringLiteral(", ") + b.kind
               + QStringLiteral(", ") + b.id.left(8) + QStringLiteral("; came: ") + b.origin + QStringLiteral("; before the block: ")
               + QString::number(b.bytes) + QStringLiteral(" bytes; done: ") + b.action + QStringLiteral("; state: ") + b.state;
        if (more > 0)
            line += QStringLiteral("; ") + QString::number(more) + QStringLiteral(" more blocks in the last 10 min");
        if (s.lines.size() < kLinesKept)   // r2 the first ones of the run (the report gives the totals of the rest)
            s.lines << QDateTime::fromMSecsSinceEpoch(now).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss ")) + line;
        ++s.runTotal;
        s.runKinds[b.network + QStringLiteral(": ") + b.kind] += 1;
        if (s.linesSaid < kLinesEach) {
            ++s.linesSaid;
        } else {   // r2 one line a minute for the rest
            line.clear();
            ++s.more;
            s.moreKinds[b.network + QStringLiteral(": ") + b.kind] += 1;
            summary = takeSummaryLocked(s, now, false);
        }
        loadLocked(s);
        QJsonObject e;
        e.insert(QStringLiteral("t"), double(now));
        e.insert(QStringLiteral("net"), b.network);
        e.insert(QStringLiteral("kind"), b.kind);
        s.entries.append(e);
        pruneLocked(s, now);
        s.dirty = true;
        data = takeWriteLocked(s, now, false, &path);
        armLocked(s);
    }
    if (!path.isEmpty())
        diskwriter::replace(path, data, diskwriter::SyncBeforeReplace);
    if (!line.isEmpty())
        qCWarning(lcGuard).noquote() << line;
    if (!summary.isEmpty())
        qCWarning(lcGuard).noquote() << summary;
    return true;
}

void flush()
{
    State &s = state();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QString path, summary;
    QByteArray data;
    {
        QMutexLocker l(&s.lock);
        data = takeWriteLocked(s, now, true, &path);
        summary = takeSummaryLocked(s, now, true);
    }
    if (!path.isEmpty())
        diskwriter::replace(path, data, diskwriter::SyncBeforeReplace);
    if (!summary.isEmpty())
        qCWarning(lcGuard).noquote() << summary;
}

void setProfileDir(const QString &profileDir)
{
    State &s = state();
    QMutexLocker l(&s.lock);
    s.file = profileDir.isEmpty() ? QString() : QDir(profileDir).filePath(QStringLiteral("data-without-transfer.json"));
    s.loaded = false;
    s.entries = QJsonArray();
}

QString reportText()
{
    State &s = state();
    QMutexLocker l(&s.lock);
    loadLocked(s);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    pruneLocked(s, now);
    if (s.lines.isEmpty() && s.entries.isEmpty())
        return QString();
    QString out;
    if (s.lines.isEmpty())
        out += QStringLiteral("none in this run\n");
    for (const QString &line : std::as_const(s.lines))
        out += line + QLatin1Char('\n');
    if (s.runTotal > 0)   // r2 the first kLinesKept above; every one of the run here
        out += QString::number(s.runTotal) + QStringLiteral(" blocked in this run, kinds: ") + kindsText(s.runKinds) + QLatin1Char('\n');
    QMap<QString, int> kinds;
    qint64 last = 0;
    for (const QJsonValue &v : std::as_const(s.entries)) {
        const QJsonObject o = v.toObject();
        kinds[o.value(QStringLiteral("net")).toString() + QStringLiteral(": ") + o.value(QStringLiteral("kind")).toString()] += 1;
        last = qMax(last, qint64(o.value(QStringLiteral("t")).toDouble()));
    }
    out += QString::number(s.entries.size()) + QStringLiteral(" blocks in the last 7 days");
    if (last > 0)
        out += QStringLiteral(", last at ") + QDateTime::fromMSecsSinceEpoch(last).toString(QStringLiteral("yyyy-MM-dd HH:mm"));
    if (!kinds.isEmpty()) {
        QStringList k;
        for (auto it = kinds.cbegin(); it != kinds.cend(); ++it)
            k << it.key() + QStringLiteral(" x") + QString::number(it.value());
        out += QStringLiteral(", kinds: ") + k.join(QStringLiteral(", "));
    }
    return out + QLatin1Char('\n');
}

QStringList linesThisRun()
{
    State &s = state();
    QMutexLocker l(&s.lock);
    return s.lines;
}

void resetForTest()
{
    State &s = state();
    QMutexLocker l(&s.lock);
    s.items.clear();
    s.lines.clear();
    s.entries = QJsonArray();
    s.loaded = false;
    s.linesSaid = s.more = s.runTotal = 0;
    s.moreKinds.clear();
    s.runKinds.clear();
    s.summaryMs = s.writeMs = 0;
    s.dirty = false;
}

QString folderKind(const QString &path, const QString &streams, const QString &incoming, const QString &temp)
{
    const auto under = [&path](const QString &dir) {
        if (dir.isEmpty())
            return false;
        const QString d = QDir::cleanPath(dir) + QLatin1Char('/');
        const QString p = QDir::cleanPath(path) + QLatin1Char('/');
#ifdef Q_OS_WIN
        return p.startsWith(d, Qt::CaseInsensitive);
#else
        return p.startsWith(d);
#endif
    };
    if (under(streams))
        return QStringLiteral("under Streams");
    if (under(incoming))
        return QStringLiteral("incoming");
    if (under(temp))
        return QStringLiteral("temp");
    return QStringLiteral("elsewhere");
}

} // namespace mx::dataguard
