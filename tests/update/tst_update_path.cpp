// SPDX-License-Identifier: GPL-3.0-or-later
// [upd-618] The update path from 6.17 to 6.18: every download in the state the user left it.
//
// One source, built in two trees: the 6.17 sources (the maker and the control checker) and the 6.18 sources (the
// checker). Each scenario NN has two test functions:
//   makeNN   runs the 6.17 engine (DownloadEngine on a real database, the real BitTorrent plugin on 127.0.0.1, the fake
//            networks of tests/engine) up to a defined point and stops it as the program does (the engine's shutdown,
//            then the networks, then the database). It leaves <MX_UPD_DIR>/live/sNN: profile/ (octomx.db, bt/ with the
//            records and resume data, incomplete/, incoming/), swarm/ (the generated content, the .torrent files) and
//            manifest.json (what the user saw at the stop).
//   checkNN  starts on that folder (the script puts a fresh copy of what the maker left at the same place first: paths in
//            the database and the resume data are absolute) and compares with the manifest: the row is there or not, the
//            same class of state, the same bytes held and verified; then (MX_UPD_PROGRESS=1, the default) it lets the
//            fake peers serve and checks that it goes on and completes byte-identical, that nothing is fetched twice (the
//            bytes the peers served after the restart), that nothing finished fetches a byte and nothing removed comes
//            back. MX_UPD_PROGRESS=0 checks only what was restored and stops again (the 6.18 -> 6.18 restart runs on
//            what such a run left).
// Every check run writes <MX_UPD_DIR>/results/<phase>/sNN.txt (one line: PASS or FAIL and why) and the messages of
// the run in <MX_UPD_DIR>/logs/<phase>/sNN.log; a message that starts with "blocked:" fails the run.
// MX_UPD_PHASE names the run (make, control, update, again, ...). tools/dev/run-update-path.sh runs it all.
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMutex>
#include <QtCore/QRegularExpression>
#include <QtCore/QSaveFile>
#include <QtCore/QSet>
#include <QtTest/QTest>

#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/torrent_info.hpp>

#include <cstring>
#include <functional>
#include <memory>

#include <QtCore/QThread>

#include <atomic>

#include "bt_node.h"
#include "core/engine/download.h"
#include "core/engine/part_store.h"
#include "core/stream/stream_service.h"
#include "engine_env.h"
#include "mxhash/ed2k.h"
#include "torrent_files.h"   // the files of a test torrent in one order on every system

using namespace mx;
using namespace mx::etest;

namespace {

// ------------------------------------------------------------------ the run's folders and messages
QString updDir() { return QDir::cleanPath(qEnvironmentVariable("MX_UPD_DIR")); }
QString phase()
{
    const QString p = qEnvironmentVariable("MX_UPD_PHASE");
    return p.isEmpty() ? QStringLiteral("adhoc") : p;
}
bool progress() { return qEnvironmentVariable("MX_UPD_PROGRESS") != QLatin1String("0"); }
QString scen(int n) { return QStringLiteral("s%1").arg(n, 2, 10, QLatin1Char('0')); }
QString scenDir(int n) { return updDir() + QStringLiteral("/live/") + scen(n); }

struct Messages {
    QMutex mutex;
    QStringList lines;
    QtMessageHandler previous = nullptr;
};
Messages &messages()
{
    static Messages m;
    return m;
}
void onMessage(QtMsgType type, const QMessageLogContext &context, const QString &text)
{
    const char *kind = type == QtDebugMsg ? "debug" : type == QtInfoMsg ? "info" : type == QtWarningMsg ? "warning" : type == QtCriticalMsg ? "critical" : "fatal";
    {
        QMutexLocker l(&messages().mutex);
        messages().lines << QStringLiteral("%1 [%2] %3").arg(QLatin1String(kind), QLatin1String(context.category ? context.category : ""), text);
    }
    if (messages().previous) messages().previous(type, context, text);
}

void writeText(const QString &path, const QString &text)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(text.toUtf8());
}

void writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(data);
}

QByteArray sha1(const QByteArray &b) { return QCryptographicHash::hash(b, QCryptographicHash::Sha1); }

// ------------------------------------------------------------------ the verdict of one run
// soft checks: every deviation is collected; a REQ that fails ends the scenario's run (what follows depends on it)
struct Verdict {
    int n;
    QString what;
    QStringList fails, notes;
    int firstMessage = 0;
    Verdict(int n, const QString &what) : n(n), what(what)
    {
        QMutexLocker l(&messages().mutex);
        firstMessage = int(messages().lines.size());
    }
    void check(bool ok, const QString &msg)
    {
        if (!ok) fails << msg;
    }
    void note(const QString &msg) { notes << msg; }
    ~Verdict()
    {
        QStringList mine;
        {
            QMutexLocker l(&messages().mutex);
            mine = messages().lines.mid(firstMessage);
        }
        for (const QString &l : std::as_const(mine)) {
            const int at = int(l.indexOf(QLatin1String("] ")));
            if (at >= 0 && l.mid(at + 2).startsWith(QLatin1String("blocked:"))) fails << QStringLiteral("log line: ") + l;
        }
        const QString base = updDir() + QLatin1Char('/');
        writeText(base + QStringLiteral("logs/%1/%2.log").arg(phase(), scen(n)), mine.join(QLatin1Char('\n')) + QLatin1Char('\n'));
        const QString line = QStringLiteral("%1 %2 %3 %4%5%6\n")
                                 .arg(scen(n), phase(), fails.isEmpty() ? QStringLiteral("PASS") : QStringLiteral("FAIL"), what,
                                      fails.isEmpty() ? QString() : QStringLiteral(" | FAILED: ") + fails.join(QStringLiteral(" | ")),
                                      notes.isEmpty() ? QString() : QStringLiteral(" | notes: ") + notes.join(QStringLiteral("; ")));
        writeText(base + QStringLiteral("results/%1/%2.txt").arg(phase(), scen(n)), line);
        if (!fails.isEmpty()) QTest::qFail(qPrintable(fails.join(QStringLiteral(" | "))), __FILE__, __LINE__);
    }
};
#define REQ(v, cond, msg)                                                                                                  \
    do {                                                                                                                   \
        if (!(cond)) {                                                                                                     \
            (v).fails << (msg);                                                                                            \
            return;                                                                                                        \
        }                                                                                                                  \
    } while (0)

// ------------------------------------------------------------------ the manifest (what the user saw at the stop)
QJsonObject loadManifest(int n)
{
    QFile f(scenDir(n) + QStringLiteral("/manifest.json"));
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
void saveManifest(int n, const QJsonObject &o)
{
    QSaveFile f(scenDir(n) + QStringLiteral("/manifest.json"));
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(o).toJson());
        f.commit();
    }
}

// the class of a state the user tells apart: running (it works on getting data, whatever it waits for), paused, queued,
// finished, error
QString stateClass(TransferState s)
{
    switch (s) {
    case TransferState::Queued: return QStringLiteral("queued");
    case TransferState::FindingSources:
    case TransferState::Connecting:
    case TransferState::RemotelyQueued:
    case TransferState::Transferring:
    case TransferState::Verifying: return QStringLiteral("running");
    case TransferState::Paused: return QStringLiteral("paused");
    case TransferState::Completed:
    case TransferState::Seeding: return QStringLiteral("finished");
    case TransferState::Error: return QStringLiteral("error");
    case TransferState::Cancelled: return QStringLiteral("cancelled");
    case TransferState::TimedOut: return QStringLiteral("timedout");
    }
    return QStringLiteral("?");
}
QJsonObject rowJson(const TransferInfo &t)
{
    QJsonObject o;
    o[QStringLiteral("id")] = t.id;
    o[QStringLiteral("name")] = t.name;
    o[QStringLiteral("savePath")] = t.savePath;
    o[QStringLiteral("size")] = double(t.size);
    o[QStringLiteral("done")] = double(t.done);
    o[QStringLiteral("state")] = int(t.state);
    o[QStringLiteral("class")] = stateClass(t.state);
    o[QStringLiteral("status")] = QString(t.statusText);
    QJsonArray files;
    for (const BundleFile &f : t.files) {
        QJsonObject fo;
        fo[QStringLiteral("path")] = f.path;
        fo[QStringLiteral("size")] = double(f.size);
        fo[QStringLiteral("done")] = double(f.done);
        fo[QStringLiteral("wanted")] = f.wanted;
        files << fo;
    }
    o[QStringLiteral("files")] = files;
    return o;
}
QString describe(const TransferInfo &t)
{
    return QStringLiteral("'%1' %2 (%3) %4/%5").arg(t.name, stateClass(t.state), QString(t.statusText)).arg(t.done).arg(t.size);
}
QString describeRows(const QList<TransferInfo> &rows)
{
    QStringList out;
    for (const TransferInfo &t : rows) out << describe(t);
    return out.isEmpty() ? QStringLiteral("no rows") : out.join(QStringLiteral(", "));
}

// ------------------------------------------------------------------ the swarm: generated content, .torrent files
struct GenFile {
    QString path;   // relative to the content folder (with the torrent's top folder for several files)
    qint64 size;
    quint32 seed;
};
QByteArray contentOf(const GenFile &f) { return randomBytes(f.size, f.seed); }

// writes the files below <dir>, makes a v1 .torrent of <dir>/<top> (a folder or one file) and returns its info-hash
QString makeTorrent(const QString &dir, const QString &top, const QList<GenFile> &files, int pieceLength, const QString &torrentPath)
{
    for (const GenFile &f : files) writeFile(dir + QLatin1Char('/') + f.path, contentOf(f));
    // the files in one order on every system (tests/core/torrent_files.h), not the deprecated file_storage + add_files
    lt::create_torrent ct(mxtest::torrentFiles(QDir::toNativeSeparators(dir + QLatin1Char('/') + top).toStdString()), pieceLength,
                          lt::create_torrent::v1_only);
    lt::error_code ec;
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(dir).toStdString(), ec);
    if (ec) return QString();
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    const QByteArray bytes(out.data(), int(out.size()));
    writeFile(torrentPath, bytes);
    const lt::add_torrent_params atp = lt::load_torrent_buffer(lt::span<char const>(bytes.constData(), bytes.size()), ec, lt::load_torrent_limits{});
    return ec || !atp.ti ? QString() : QString::fromLatin1(QByteArray(atp.ti->info_hashes().v1.data(), 20).toHex());
}

QJsonArray filesJson(const QList<GenFile> &files)
{
    QJsonArray a;
    for (const GenFile &f : files) {
        QJsonObject o;
        o[QStringLiteral("path")] = f.path;
        o[QStringLiteral("size")] = double(f.size);
        o[QStringLiteral("seed")] = double(f.seed);
        a << o;
    }
    return a;
}
QList<GenFile> filesFrom(const QJsonArray &a)
{
    QList<GenFile> out;
    for (const QJsonValue &v : a) {
        const QJsonObject o = v.toObject();
        out << GenFile{o.value(QStringLiteral("path")).toString(), qint64(o.value(QStringLiteral("size")).toDouble()),
                       quint32(o.value(QStringLiteral("seed")).toDouble())};
    }
    return out;
}

// a peer of the swarm: a fresh node each run (its folder below the scenario's, outside the user's profile)
std::unique_ptr<BtNode> peerNode(int n, const QString &tag)
{
    const QString dir = scenDir(n) + QStringLiteral("/peers/") + tag + QLatin1Char('-') + phase();
    QDir(dir).removeRecursively();
    auto node = std::make_unique<BtNode>(dir);
    if (!node->start()) return nullptr;
    return node;
}
// a seed of the torrent from the generated content (libtorrent checks the files it finds and seeds them)
std::unique_ptr<BtNode> seeder(int n, const QString &tid, const QString &torrentFile, QString *why, const QString &tag = QStringLiteral("seed"))
{
    auto node = peerNode(n, tag);
    if (!node) { *why = QStringLiteral("the seed's node did not start"); return nullptr; }
    QString err;
    if (node->be->addTorrent(torrentFile, {}, scenDir(n) + QStringLiteral("/swarm/content"), false, {}, &err) != tid) {
        *why = QStringLiteral("the seed did not take the torrent: ") + err;
        return nullptr;
    }
    if (!QTest::qWaitFor([&] { return node->be->snapshot(tid).finished; }, 60000)) {
        *why = QStringLiteral("the seed did not find its files complete");
        return nullptr;
    }
    return node;
}
std::unique_ptr<BtNode> leecher(int n, const QString &tid, const QString &torrentFile, QString *why)
{
    auto node = peerNode(n, QStringLiteral("leech"));
    if (!node) { *why = QStringLiteral("the leecher's node did not start"); return nullptr; }
    QString err;
    const QString dir = scenDir(n) + QStringLiteral("/peers/leech-data-") + phase();
    QDir(dir).removeRecursively();
    if (node->be->addTorrent(torrentFile, {}, dir, false, {}, &err) != tid) {
        *why = QStringLiteral("the leecher did not take the torrent: ") + err;
        return nullptr;
    }
    return node;
}
qint64 uploadedBy(BtNode *node, const QString &tid)
{
    if (!node) return 0;
    QTest::qWait(1500);   // the plugin's status is read once a second
    return node->be->snapshot(tid).uploadedBytes;
}

// ------------------------------------------------------------------ the user's program: engine + BitTorrent plugin
struct Rig {
    std::unique_ptr<Env> env;
    std::unique_ptr<BtNode> node;
    std::unique_ptr<stream::StreamService> streams;   // as RealCore: its start cleans the stream caches of earlier runs
    bool upDone = false;
    // fresh: the maker's new profile; otherwise the folder as it is
    Rig(int n, bool fresh)
    {
        if (fresh) QDir(scenDir(n)).removeRecursively();
        env = std::make_unique<Env>(scen(n) + QStringLiteral("/profile"), false, !fresh);
        node = std::make_unique<BtNode>(env->root, /*limitLan*/ true);
    }
    // the program's order (RealCore::start): the networks start, then the engine restores its list, then the streams
    bool up(int downBps = 0)
    {
        if (!node->start()) return false;
        if (downBps > 0) node->ctl->setRateLimits(downBps, 0);
        env->engineUp(node->be, node->plugin.get());
        streams = std::make_unique<stream::StreamService>(&env->settings, nullptr, env->engine.get(), nullptr, node->be, env->root);
        streams->start();
        upDone = true;
        return true;
    }
    // the program's quit (RealCore::shutdown): the streams, the engine, then the networks, then the database
    void quit()
    {
        if (!upDone) return;
        upDone = false;
        if (streams) streams->shutdown();
        streams.reset();
        env->engineDown(true);
        node->plugin->stop();
    }
    // the program ends without its quit (a kill as far as a test in one process can: no shutdown, only what was saved)
    void kill()
    {
        if (!upDone) return;
        upDone = false;
        streams.reset();
        env->engineDown(false);
    }
    ~Rig()
    {
        quit();
        node.reset();
        env.reset();
    }
    DownloadEngine *engine() const { return env->engine.get(); }
    TorrentBackend *be() const { return node->be; }
    bool hasRow(const QString &id) const
    {
        for (const TransferInfo &t : engine()->downloads())
            if (t.id == id) return true;
        return false;
    }
    TransferInfo row(const QString &id) const { return engine()->transfer(id); }
    QString rows() const { return describeRows(engine()->downloads()); }
};

// the files of a torrent below its save path, against the generated content
QStringList differences(const QString &savePath, const QList<GenFile> &files, const QList<int> &which)
{
    QStringList out;
    for (int i : which) {
        const GenFile &f = files.at(i);
        const QByteArray got = readFile(savePath + QLatin1Char('/') + f.path);
        if (got.size() != f.size) out << QStringLiteral("%1: %2 of %3 bytes").arg(f.path).arg(got.size()).arg(f.size);
        else if (sha1(got) != sha1(contentOf(f))) out << QStringLiteral("%1: other bytes").arg(f.path);
    }
    return out;
}

bool finishedState(TransferState s) { return s == TransferState::Completed || s == TransferState::Seeding; }

// every file below a folder (relative paths), for "nothing new appears"
QStringList listing(const QString &dir)
{
    QStringList out;
    QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) out << QDir(dir).relativeFilePath(it.next());
    out.sort();
    return out;
}

// what the library tells the networks it shares (the program: Library::sharedFilesUpdated -> every plugin)
QList<SharedFile> sharedList(const QStringList &paths)
{
    QList<SharedFile> l;
    for (const QString &p : paths) {
        SharedFile s;
        s.path = p;
        s.name = QFileInfo(p).fileName();
        s.size = QFileInfo(p).size();
        s.mtime = QFileInfo(p).lastModified();
        l << s;
    }
    return l;
}

// holds one step of a part store's I/O thread ("final check" or "move") until released (tests/engine
// tst_engine_remove_finishing.cpp); a held final check lets go when its cancel flag is set
struct Hold {
    QString step;
    std::atomic<bool> entered{false}, release{false}, cancelled{false};
    explicit Hold(const QString &s) : step(s)
    {
        engine::PartStore::setTestHold([this](const QString &st, const std::atomic<bool> *cancel) {
            if (st != step || entered.exchange(true)) return;
            while (!release.load()) {
                if (cancel && cancel->load()) {
                    cancelled = true;
                    return;
                }
                QThread::msleep(2);
            }
        });
    }
    ~Hold()
    {
        release = true;
        engine::PartStore::setTestHold({});
    }
};

// a torrent download of the user from a seed of the swarm
struct TorrentCase {
    QString tid, tfile, id;
    QList<GenFile> files;
    std::unique_ptr<BtNode> seed;
    qint64 total() const
    {
        qint64 t = 0;
        for (const GenFile &f : files) t += f.size;
        return t;
    }
};
bool newTorrent(Rig &rig, int n, const QString &tag, const QString &top, const QList<GenFile> &files, TorrentCase &c, QString *why)
{
    c.files = files;
    c.tfile = scenDir(n) + QStringLiteral("/swarm/") + tag + QStringLiteral(".torrent");
    c.tid = makeTorrent(scenDir(n) + QStringLiteral("/swarm/content"), top, files, 32768, c.tfile);
    if (c.tid.isEmpty()) { *why = QStringLiteral("no torrent made"); return false; }
    c.seed = seeder(n, c.tid, c.tfile, why, QStringLiteral("seed-") + tag);
    if (!c.seed) return false;
    DownloadRequest r;
    r.uri = c.tfile;
    c.id = rig.engine()->download(r);
    if (c.id.isEmpty()) { *why = QStringLiteral("no download of ") + tag; return false; }
    if (!QTest::qWaitFor([&] { return !rig.be()->snapshot(c.tid).id.isEmpty(); }, 30000)) { *why = tag + QStringLiteral(" is not in the session"); return false; }
    rig.node->ctl->addPeer(c.tid, c.seed->endpoint());
    return true;
}

// an eD2k-style download (the fake network of the engine tests): the file, its part hashes, one source
DownloadRequest ed2kRequest(const QString &name, const QByteArray &data, const SearchSource &src, int hashKinds = 2)
{
    DownloadRequest r;
    r.name = name;
    r.size = data.size();
    r.hashes = hashesOf(data, hashKinds);
    r.sources = {src};
    return r;
}
TestPlugin *ed2kNet(Rig &rig) { return rig.env->addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources); }

// the part files of the incomplete folder that belong to a download (its id in their names)
QStringList partFilesOf(Rig &rig, const QString &id)
{
    QStringList out;
    for (const QString &f : listing(rig.env->root + QStringLiteral("/incomplete")))
        if (f.contains(id)) out << f;
    return out;
}

} // namespace

class TstUpdatePath : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    // 1. a torrent download in progress at 40 %, one file unticked while it ran
    void make01();
    void check01();
    // 2. a multi-file torrent paused by the user
    void make02();
    void check02();
    // 3. a finished torrent seeding with its row
    void make03();
    void check03();
    // 4. a finished torrent seeding without a row (removed from the list, data kept: seeded as a torrent)
    void make04();
    void check04();
    // 5. a torrent whose folder is away at the start (the drive not there), back at the next start
    void make05();
    void check05();
    // 6. an eD2k-style download with verified parts and unverified bytes in its part file
    void make06();
    void check06();
    // 7. a download from eD2k taken over by a torrent (promotion), then running on the torrent
    void make07();
    void check07();
    // 8. downloads removed with "keep the files" and with delete shortly before the stop
    void make08();
    void check08();
    // 9. a download queued, never started
    void make09();
    void check09();
    // 10. a download in the Error state
    void make10();
    void check10();
    // 11. a stream leftover (Play)
    void make11();
    void check11();
    // 12. a download whose final check the quit cut (it completed while the program was stopping)
    void make12();
    void check12();
    // 13. a download whose move to the incoming folder "Close now" cut
    void make13();
    void check13();
    // 14. a download killed in its final check (no quit at all)
    void make14();
    void check14();
    // 15. an eD2k part file with a complete unit not yet verified, its folder away at the start and back while it runs
    void make15();
    void check15();
};

void TstUpdatePath::initTestCase()
{
    QVERIFY2(!updDir().isEmpty() && QDir::isAbsolutePath(updDir()), "MX_UPD_DIR must name an absolute folder");
    messages().previous = qInstallMessageHandler(&onMessage);
    qInfo("update path: phase %s, progress %d, folder %s, version %s", qPrintable(phase()), int(progress()), qPrintable(updDir()), MX_VERSION_STRING);
}

// =================================================================== 1. a torrent at 40 %, one file unticked while it ran
namespace s01 {
const QString top = QStringLiteral("Atlas Field Notes");
QList<GenFile> files()
{
    return {{top + QStringLiteral("/01 Coast.dat"), 3 * 1024 * 1024 + 17, 101},
            {top + QStringLiteral("/02 Ridge.dat"), 2 * 1024 * 1024, 102},
            {top + QStringLiteral("/03 Delta.dat"), 1536 * 1024 + 5, 103},
            {top + QStringLiteral("/04 Basin.dat"), 2 * 1024 * 1024 + 123, 104}};
}
} // namespace s01

void TstUpdatePath::make01()
{
    const int n = 1;
    Verdict v(n, QStringLiteral("make: torrent at 40 %, file 3 unticked while it ran"));
    Rig rig(n, true);
    const QList<GenFile> files = s01::files();
    const QString tfile = scenDir(n) + QStringLiteral("/swarm/atlas.torrent");
    const QString tid = makeTorrent(scenDir(n) + QStringLiteral("/swarm/content"), s01::top, files, 32768, tfile);
    REQ(v, !tid.isEmpty(), QStringLiteral("no torrent made"));
    QString why;
    auto seed = seeder(n, tid, tfile, &why);
    REQ(v, seed, why);
    REQ(v, rig.up(600 * 1024), QStringLiteral("the program did not start"));
    DownloadRequest r;
    r.uri = tfile;
    const QString id = rig.engine()->download(r);
    REQ(v, !id.isEmpty(), QStringLiteral("no download"));
    REQ(v, QTest::qWaitFor([&] { return rig.row(id).files.size() == 4 && rig.be()->snapshot(tid).hasMetadata; }, 30000), QStringLiteral("no file list"));
    rig.node->ctl->addPeer(tid, seed->endpoint());
    qint64 all = 0;
    for (const GenFile &f : files) all += f.size;
    // the user unticks file 3 once it has some data (libtorrent wrote into it)
    REQ(v, QTest::qWaitFor([&] { const TorrentSnapshot s = rig.be()->snapshot(tid); return s.files.size() == 4 && s.files[2].done > 0 && s.totalDone >= all / 5; }, 120000),
        QStringLiteral("file 3 got no data: ") + describe(rig.row(id)));
    rig.engine()->setWantedFiles(id, {0, 1, 3});
    const qint64 wanted = files[0].size + files[1].size + files[3].size;
    REQ(v, QTest::qWaitFor([&] { return rig.be()->snapshot(tid).totalDone >= wanted * 2 / 5 && rig.be()->snapshot(tid).totalSize == wanted; }, 120000),
        QStringLiteral("not at 40 %: ") + describe(rig.row(id)));
    seed.reset();   // the swarm goes: what the program holds stays where it is
    QTest::qWait(2500);
    const TransferInfo t = rig.row(id);
    const TorrentSnapshot s = rig.be()->snapshot(tid);
    QJsonObject m;
    m[QStringLiteral("id")] = id;
    m[QStringLiteral("tid")] = tid;
    m[QStringLiteral("torrentFile")] = tfile;
    m[QStringLiteral("files")] = filesJson(files);
    m[QStringLiteral("pieceLength")] = s.pieceLength;
    m[QStringLiteral("wantedBytes")] = double(wanted);
    m[QStringLiteral("btDone")] = double(s.totalDone);
    m[QStringLiteral("file3Done")] = double(s.files.value(2).done);
    m[QStringLiteral("savePath")] = s.savePath;
    m[QStringLiteral("row")] = rowJson(t);
    m[QStringLiteral("disk")] = QJsonArray::fromStringList(listing(s.savePath + QLatin1Char('/') + s01::top));
    saveManifest(n, m);
    v.note(QStringLiteral("left at %1 of %2 wanted bytes (file 3 holds %3); on disk: %4; %5")
               .arg(s.totalDone).arg(wanted).arg(s.files.value(2).done).arg(listing(s.savePath + QLatin1Char('/') + s01::top).join(QLatin1Char(','))).arg(describe(t)));
    v.check(stateClass(t.state) == QLatin1String("running"), QStringLiteral("not running at the stop: ") + describe(t));
    rig.quit();
}

void TstUpdatePath::check01()
{
    const int n = 1;
    Verdict v(n, QStringLiteral("torrent at 40 %, file 3 unticked while it ran"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("id")).toString(), tid = m.value(QStringLiteral("tid")).toString();
    const QJsonObject was = m.value(QStringLiteral("row")).toObject();
    const QList<GenFile> files = filesFrom(m.value(QStringLiteral("files")).toArray());
    const qint64 btDone = qint64(m.value(QStringLiteral("btDone")).toDouble());
    const qint64 wanted = qint64(m.value(QStringLiteral("wantedBytes")).toDouble());
    const int L = m.value(QStringLiteral("pieceLength")).toInt();
    const QString savePath = m.value(QStringLiteral("savePath")).toString();
    Rig rig(n, false);
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone: ") + rig.rows());
    REQ(v, QTest::qWaitFor([&] { return rig.be()->snapshot(tid).hasMetadata; }, 30000), QStringLiteral("the torrent is not in the session"));
    (void)QTest::qWaitFor([&] { return rig.be()->snapshot(tid).totalDone >= btDone && rig.row(id).done >= qint64(was.value(QStringLiteral("done")).toDouble()); }, 10000);
    QTest::qWait(2000);
    {
        const TransferInfo t = rig.row(id);
        const TorrentSnapshot s = rig.be()->snapshot(tid);
        const QStringList disk = listing(savePath + QLatin1Char('/') + s01::top);
        v.note(QStringLiteral("restored: %1, libtorrent %2 of %3; on disk: %4").arg(describe(t)).arg(s.totalDone).arg(wanted).arg(disk.join(QLatin1Char(','))));
        v.check(stateClass(t.state) == was.value(QStringLiteral("class")).toString(),
                QStringLiteral("state %1 (%2), was %3 (%4)").arg(stateClass(t.state), QString(t.statusText), was.value(QStringLiteral("class")).toString(),
                                                                 was.value(QStringLiteral("status")).toString()));
        v.check(s.totalDone >= btDone, QStringLiteral("verified bytes lost: libtorrent holds %1, held %2 at the stop").arg(s.totalDone).arg(btDone));
        v.check(t.done >= qint64(was.value(QStringLiteral("done")).toDouble()),
                QStringLiteral("the row shows %1 bytes, %2 at the stop").arg(t.done).arg(qint64(was.value(QStringLiteral("done")).toDouble())));
        v.check(!s.paused, QStringLiteral("the torrent is paused in the session"));
        v.check(s.files.size() == 4 && s.files[2].priority == 0 && s.files[0].priority > 0 && s.files[1].priority > 0 && s.files[3].priority > 0,
                QStringLiteral("the files' choice changed in the session"));
        v.check(t.files.size() == 4 && !t.files[2].wanted && t.files[0].wanted && t.files[1].wanted && t.files[3].wanted,
                QStringLiteral("the row's ticks changed"));
        QStringList names;
        for (const TorrentFile &f : s.files) names << f.path;
        QStringList want;
        for (const GenFile &f : files) want << f.path;
        v.check(names == want, QStringLiteral("the torrent's file names changed: ") + names.join(QStringLiteral(", ")));
        // the unticked file's own data may go (6.17 drops it: [frag-611]); the wanted files stay, and nothing new appears
        const QStringList wasDisk = m.value(QStringLiteral("disk")).toVariant().toStringList();
        QStringList wantedWas = wasDisk, wantedNow = disk;
        // [upd-618] a stop that cut 6.17's drop of file 3 leaves it set aside (".03 Delta.dat.octomx-<mark>", bt_drop.cpp): the
        // next start takes the drop up. That file is file 3's too
        static const QRegularExpression file3(QStringLiteral("^(03 Delta\\.dat|\\.03 Delta\\.dat\\.octomx-[0-9a-f]{8})$"));
        wantedWas.removeIf([](const QString &f) { return file3.match(f).hasMatch(); });
        wantedNow.removeIf([](const QString &f) { return file3.match(f).hasMatch(); });
        v.check(wantedNow == wantedWas, QStringLiteral("the files on disk changed: %1, were %2").arg(disk.join(QLatin1Char(',')), wasDisk.join(QLatin1Char(','))));
        if (!disk.contains(QStringLiteral("03 Delta.dat")) && wasDisk.contains(QStringLiteral("03 Delta.dat")))
            v.note(QStringLiteral("the unticked file 3 is no longer on disk"));
    }
    if (!progress()) return;
    QString why;
    auto seed = seeder(n, tid, m.value(QStringLiteral("torrentFile")).toString(), &why);
    REQ(v, seed, why);
    rig.node->ctl->addPeer(tid, seed->endpoint());
    REQ(v, QTest::qWaitFor([&] { return finishedState(rig.row(id).state); }, 180000), QStringLiteral("did not complete: ") + describe(rig.row(id)));
    const qint64 served = uploadedBy(seed.get(), tid);
    // the seed serves whole pieces: the pieces the unticked file shares with its neighbours are counted in full
    v.check(served <= wanted - btDone + 4LL * L, QStringLiteral("fetched again: the seed served %1 bytes, %2 were missing").arg(served).arg(wanted - btDone));
    v.note(QStringLiteral("after the restart the seed served %1 bytes for %2 missing").arg(served).arg(wanted - btDone));
    const TorrentSnapshot s = rig.be()->snapshot(tid);
    const QStringList diff = differences(s.savePath, files, {0, 1, 3});
    v.check(diff.isEmpty(), QStringLiteral("files not identical: ") + diff.join(QStringLiteral(", ")));
    v.check(s.files.size() == 4 && s.files[2].done < files[2].size, QStringLiteral("the unticked file was downloaded"));
    rig.quit();
}

// =================================================================== 2. a multi-file torrent paused by the user
namespace s02 {
const QString top = QStringLiteral("Harbor Sketches");
QList<GenFile> files()
{
    return {{top + QStringLiteral("/morning.dat"), 2 * 1024 * 1024 + 99, 201},
            {top + QStringLiteral("/noon/high tide.dat"), 2560 * 1024, 202},
            {top + QStringLiteral("/evening.dat"), 1024 * 1024 + 1, 203}};
}
} // namespace s02

void TstUpdatePath::make02()
{
    const int n = 2;
    Verdict v(n, QStringLiteral("make: multi-file torrent paused by the user"));
    Rig rig(n, true);
    const QList<GenFile> files = s02::files();
    const QString tfile = scenDir(n) + QStringLiteral("/swarm/harbor.torrent");
    const QString tid = makeTorrent(scenDir(n) + QStringLiteral("/swarm/content"), s02::top, files, 32768, tfile);
    REQ(v, !tid.isEmpty(), QStringLiteral("no torrent made"));
    QString why;
    auto seed = seeder(n, tid, tfile, &why);
    REQ(v, seed, why);
    REQ(v, rig.up(600 * 1024), QStringLiteral("the program did not start"));
    DownloadRequest r;
    r.uri = tfile;
    const QString id = rig.engine()->download(r);
    REQ(v, !id.isEmpty(), QStringLiteral("no download"));
    REQ(v, QTest::qWaitFor([&] { return !rig.be()->snapshot(tid).id.isEmpty(); }, 30000), QStringLiteral("not in the session"));
    rig.node->ctl->addPeer(tid, seed->endpoint());
    qint64 total = 0;
    for (const GenFile &f : files) total += f.size;
    REQ(v, QTest::qWaitFor([&] { return rig.be()->snapshot(tid).totalDone >= total * 3 / 10; }, 120000),
        QStringLiteral("not at 30 %: ") + describe(rig.row(id)));
    rig.engine()->pause(id);
    REQ(v, QTest::qWaitFor([&] { return rig.row(id).state == TransferState::Paused; }, 20000), QStringLiteral("not paused: ") + describe(rig.row(id)));
    seed.reset();
    QTest::qWait(2500);
    const TransferInfo t = rig.row(id);
    const TorrentSnapshot s = rig.be()->snapshot(tid);
    QJsonObject m;
    m[QStringLiteral("id")] = id;
    m[QStringLiteral("tid")] = tid;
    m[QStringLiteral("torrentFile")] = tfile;
    m[QStringLiteral("files")] = filesJson(files);
    m[QStringLiteral("pieceLength")] = s.pieceLength;
    m[QStringLiteral("wantedBytes")] = double(total);
    m[QStringLiteral("btDone")] = double(s.totalDone);
    m[QStringLiteral("row")] = rowJson(t);
    saveManifest(n, m);
    v.note(QStringLiteral("paused at %1 of %2 bytes; %3").arg(s.totalDone).arg(total).arg(describe(t)));
    rig.quit();
}

void TstUpdatePath::check02()
{
    const int n = 2;
    Verdict v(n, QStringLiteral("multi-file torrent paused by the user"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("id")).toString(), tid = m.value(QStringLiteral("tid")).toString();
    const QList<GenFile> files = filesFrom(m.value(QStringLiteral("files")).toArray());
    const qint64 btDone = qint64(m.value(QStringLiteral("btDone")).toDouble());
    const qint64 total = qint64(m.value(QStringLiteral("wantedBytes")).toDouble());
    const int L = m.value(QStringLiteral("pieceLength")).toInt();
    Rig rig(n, false);
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone: ") + rig.rows());
    REQ(v, QTest::qWaitFor([&] { return rig.be()->snapshot(tid).hasMetadata; }, 30000), QStringLiteral("the torrent is not in the session"));
    QTest::qWait(3000);
    {
        const TransferInfo t = rig.row(id);
        const TorrentSnapshot s = rig.be()->snapshot(tid);
        v.note(QStringLiteral("restored: %1, libtorrent %2 of %3").arg(describe(t)).arg(s.totalDone).arg(total));
        v.check(t.state == TransferState::Paused, QStringLiteral("not paused after the start: ") + describe(t));
        v.check(s.paused, QStringLiteral("the torrent runs in the session"));
        v.check(s.totalDone >= btDone, QStringLiteral("verified bytes lost: libtorrent holds %1, held %2 at the stop").arg(s.totalDone).arg(btDone));
    }
    // a seed comes: a paused download takes nothing
    QString why;
    auto seed = seeder(n, tid, m.value(QStringLiteral("torrentFile")).toString(), &why);
    REQ(v, seed, why);
    rig.node->ctl->addPeer(tid, seed->endpoint());
    QTest::qWait(5000);
    const qint64 whilePaused = uploadedBy(seed.get(), tid);
    v.check(whilePaused == 0, QStringLiteral("the paused download took %1 bytes").arg(whilePaused));
    v.check(rig.row(id).state == TransferState::Paused, QStringLiteral("no longer paused with a seed there: ") + describe(rig.row(id)));
    if (!progress()) return;
    rig.engine()->resume(id);
    REQ(v, QTest::qWaitFor([&] { return finishedState(rig.row(id).state); }, 180000), QStringLiteral("did not complete after Resume: ") + describe(rig.row(id)));
    const qint64 served = uploadedBy(seed.get(), tid);
    v.check(served <= total - btDone + 2LL * L, QStringLiteral("fetched again: the seed served %1 bytes, %2 were missing").arg(served).arg(total - btDone));
    v.note(QStringLiteral("after Resume the seed served %1 bytes for %2 missing").arg(served).arg(total - btDone));
    const QStringList diff = differences(rig.be()->snapshot(tid).savePath, files, {0, 1, 2});
    v.check(diff.isEmpty(), QStringLiteral("files not identical: ") + diff.join(QStringLiteral(", ")));
    rig.quit();
}

// =================================================================== 3. a finished torrent seeding with its row
namespace s03 {
QList<GenFile> files() { return {{QStringLiteral("Lantern Survey.dat"), 4 * 1024 * 1024 + 321, 301}}; }
} // namespace s03

void TstUpdatePath::make03()
{
    const int n = 3;
    Verdict v(n, QStringLiteral("make: finished torrent seeding with its row"));
    Rig rig(n, true);
    const QList<GenFile> files = s03::files();
    const QString tfile = scenDir(n) + QStringLiteral("/swarm/lantern.torrent");
    const QString tid = makeTorrent(scenDir(n) + QStringLiteral("/swarm/content"), files[0].path, files, 32768, tfile);
    REQ(v, !tid.isEmpty(), QStringLiteral("no torrent made"));
    QString why;
    auto seed = seeder(n, tid, tfile, &why);
    REQ(v, seed, why);
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    DownloadRequest r;
    r.uri = tfile;
    const QString id = rig.engine()->download(r);
    REQ(v, !id.isEmpty(), QStringLiteral("no download"));
    REQ(v, QTest::qWaitFor([&] { return !rig.be()->snapshot(tid).id.isEmpty(); }, 30000), QStringLiteral("not in the session"));
    rig.node->ctl->addPeer(tid, seed->endpoint());
    REQ(v, QTest::qWaitFor([&] { return finishedState(rig.row(id).state); }, 120000), QStringLiteral("did not finish: ") + describe(rig.row(id)));
    seed.reset();
    QTest::qWait(2500);
    const TransferInfo t = rig.row(id);
    const TorrentSnapshot s = rig.be()->snapshot(tid);
    QJsonObject m;
    m[QStringLiteral("id")] = id;
    m[QStringLiteral("tid")] = tid;
    m[QStringLiteral("torrentFile")] = tfile;
    m[QStringLiteral("files")] = filesJson(files);
    m[QStringLiteral("savePath")] = s.savePath;
    m[QStringLiteral("row")] = rowJson(t);
    saveManifest(n, m);
    v.note(QStringLiteral("finished: %1 in %2").arg(describe(t), s.savePath));
    v.check(differences(s.savePath, files, {0}).isEmpty(), QStringLiteral("the finished file differs already in 6.17"));
    rig.quit();
}

void TstUpdatePath::check03()
{
    const int n = 3;
    Verdict v(n, QStringLiteral("finished torrent seeding with its row"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("id")).toString(), tid = m.value(QStringLiteral("tid")).toString();
    const QString tfile = m.value(QStringLiteral("torrentFile")).toString();
    const QJsonObject was = m.value(QStringLiteral("row")).toObject();
    const QList<GenFile> files = filesFrom(m.value(QStringLiteral("files")).toArray());
    const QString savePath = m.value(QStringLiteral("savePath")).toString();
    Rig rig(n, false);
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone: ") + rig.rows());
    REQ(v, QTest::qWaitFor([&] { return rig.be()->snapshot(tid).hasMetadata; }, 30000), QStringLiteral("the torrent is not in the session"));
    QTest::qWait(3000);
    {
        const TransferInfo t = rig.row(id);
        const TorrentSnapshot s = rig.be()->snapshot(tid);
        v.note(QStringLiteral("restored: %1").arg(describe(t)));
        v.check(finishedState(t.state), QStringLiteral("not finished after the start: %1 (was %2)").arg(describe(t), was.value(QStringLiteral("status")).toString()));
        v.check(t.done == t.size && t.size == files[0].size, QStringLiteral("the row shows %1 of %2 bytes").arg(t.done).arg(t.size));
        v.check(s.finished, QStringLiteral("the torrent is not finished in the session: %1 of %2").arg(s.totalDone).arg(s.totalSize));
        v.check(s.savePath == savePath, QStringLiteral("save path %1, was %2").arg(s.savePath, savePath));
        v.check(differences(savePath, files, {0}).isEmpty(), QStringLiteral("the finished file changed"));
    }
    // a seed comes: nothing is fetched; a leecher comes: it gets the file from us (the item still seeds)
    QString why;
    auto seed = seeder(n, tid, tfile, &why);
    REQ(v, seed, why);
    rig.node->ctl->addPeer(tid, seed->endpoint());
    QTest::qWait(4000);
    const qint64 fetched = uploadedBy(seed.get(), tid);
    v.check(fetched == 0, QStringLiteral("the finished item fetched %1 bytes").arg(fetched));
    seed.reset();
    auto leech = leecher(n, tid, tfile, &why);
    REQ(v, leech, why);
    leech->ctl->addPeer(tid, rig.node->endpoint());
    const bool got = QTest::qWaitFor([&] { return leech->be->snapshot(tid).finished; }, 60000);
    v.check(got, QStringLiteral("a leecher got %1 of %2 bytes from us in 60 s: the finished item does not seed")
                     .arg(leech->be->snapshot(tid).totalDone).arg(files[0].size));
    v.check(finishedState(rig.row(id).state), QStringLiteral("not finished at the end: ") + describe(rig.row(id)));
    v.check(differences(savePath, files, {0}).isEmpty(), QStringLiteral("the finished file changed"));
    rig.quit();
}

// =================================================================== 4. a finished torrent seeding without a row
void TstUpdatePath::make04()
{
    const int n = 4;
    Verdict v(n, QStringLiteral("make: finished torrent seeding without a row"));
    Rig rig(n, true);
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    TorrentCase c;
    QString why;
    REQ(v, newTorrent(rig, n, QStringLiteral("quarry"), QStringLiteral("Quarry Echoes.dat"), {{QStringLiteral("Quarry Echoes.dat"), 3 * 1024 * 1024 + 7, 401}}, c, &why), why);
    REQ(v, QTest::qWaitFor([&] { return finishedState(rig.row(c.id).state); }, 120000), QStringLiteral("did not finish: ") + describe(rig.row(c.id)));
    c.seed.reset();
    QTest::qWait(1500);
    const QString save = rig.be()->snapshot(c.tid).savePath;
    const QString file = save + QStringLiteral("/Quarry Echoes.dat");
    rig.node->plugin->setSharedFiles(sharedList({file}));   // the library shares the finished file
    QTest::qWait(1000);
    rig.engine()->removeDownload(c.id, FileRemoval::Keep);
    REQ(v, rig.engine()->downloads().isEmpty(), QStringLiteral("the row stayed: ") + rig.rows());
    const QString rowless = rig.env->root + QStringLiteral("/bt/torrents/rowless.json");
    REQ(v, QTest::qWaitFor([&] { return readFile(rowless).contains(c.tid.toLatin1()); }, 15000), QStringLiteral("no rowless note"));
    REQ(v, rig.be()->torrents().contains(c.tid) && rig.be()->snapshot(c.tid).noRow, QStringLiteral("not seeded without a row"));
    QJsonObject m;
    m[QStringLiteral("id")] = c.id;
    m[QStringLiteral("tid")] = c.tid;
    m[QStringLiteral("torrentFile")] = c.tfile;
    m[QStringLiteral("files")] = filesJson(c.files);
    m[QStringLiteral("savePath")] = save;
    m[QStringLiteral("file")] = file;
    saveManifest(n, m);
    v.note(QStringLiteral("seeded without a row: %1").arg(file));
    rig.quit();
}

void TstUpdatePath::check04()
{
    const int n = 4;
    Verdict v(n, QStringLiteral("finished torrent seeding without a row"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("id")).toString(), tid = m.value(QStringLiteral("tid")).toString();
    const QString tfile = m.value(QStringLiteral("torrentFile")).toString(), file = m.value(QStringLiteral("file")).toString();
    const QList<GenFile> files = filesFrom(m.value(QStringLiteral("files")).toArray());
    const QString save = m.value(QStringLiteral("savePath")).toString();
    Rig rig(n, false);
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    QTest::qWait(3000);
    v.check(rig.engine()->downloads().isEmpty(), QStringLiteral("a row came back: ") + rig.rows());
    for (const TransferInfo &k : rig.engine()->keptDownloads())
        v.check(k.id != id, QStringLiteral("it is among the kept downloads: ") + describe(k));
    REQ(v, rig.be()->torrents().contains(tid), QStringLiteral("the torrent is not in the session"));
    rig.node->plugin->setSharedFiles(sharedList({file}));   // the library's first list
    const bool running = QTest::qWaitFor([&] { return rig.be()->snapshot(tid).hasMetadata && !rig.be()->snapshot(tid).paused; }, 30000);
    // [upd-618] then it is finished once libtorrent has looked at its resume data (QTRY style: on a loaded machine that look
    // can take seconds after the resume). What it does meanwhile is noted: a check of its pieces (state Verifying, a check
    // planned or running) would be a read of the whole file at this start
    QElapsedTimer clock;
    clock.start();
    QStringList seen;
    bool checked = false;
    const bool finished = QTest::qWaitFor([&] {
        const TorrentSnapshot x = rig.be()->snapshot(tid);
        const QString st = QStringLiteral("%1/%2%3").arg(int(x.state)).arg(x.statusText, x.checkPending ? QStringLiteral(" check pending") : QString());
        if (seen.isEmpty() || seen.last() != st) seen << st;
        checked = checked || x.state == TransferState::Verifying || x.checkPending || x.checkPpm >= 0;
        return x.finished;
    }, 120000);
    const TorrentSnapshot s = rig.be()->snapshot(tid);
    v.note(QStringLiteral("in the session: noRow %1, paused %2, finished %3 after %4 ms, %5 of %6; states while it got there: %7; its pieces checked: %8")
               .arg(s.noRow).arg(s.paused).arg(s.finished).arg(clock.elapsed()).arg(s.totalDone).arg(s.totalSize).arg(seen.join(QStringLiteral(" > ")))
               .arg(checked ? QStringLiteral("yes") : QStringLiteral("no")));
    v.check(running, QStringLiteral("it does not seed (paused or without metadata) once its file is shared"));
    v.check(finished, QStringLiteral("not finished in the session within 120 s"));
    v.check(s.noRow, QStringLiteral("not marked as without a row"));
    v.check(differences(save, files, {0}).isEmpty(), QStringLiteral("the file changed"));
    QString why;
    auto seed = seeder(n, tid, tfile, &why);
    REQ(v, seed, why);
    rig.node->ctl->addPeer(tid, seed->endpoint());
    QTest::qWait(4000);
    const qint64 fetched = uploadedBy(seed.get(), tid);
    v.check(fetched == 0, QStringLiteral("the seeded item fetched %1 bytes").arg(fetched));
    seed.reset();
    auto leech = leecher(n, tid, tfile, &why);
    REQ(v, leech, why);
    leech->ctl->addPeer(tid, rig.node->endpoint());
    const bool got = QTest::qWaitFor([&] { return leech->be->snapshot(tid).finished; }, 60000);
    v.check(got, QStringLiteral("a leecher got %1 of %2 bytes from us in 60 s: it does not seed").arg(leech->be->snapshot(tid).totalDone).arg(files[0].size));
    v.check(rig.engine()->downloads().isEmpty(), QStringLiteral("a row came back: ") + rig.rows());
    v.check(differences(save, files, {0}).isEmpty(), QStringLiteral("the file changed"));
    rig.quit();
}

// =================================================================== 5. a torrent whose folder is away at the start
namespace s05 {
const QString top = QStringLiteral("Glacier Logs");
QList<GenFile> files()
{
    return {{top + QStringLiteral("/north face.dat"), 3 * 1024 * 1024 + 11, 501}, {top + QStringLiteral("/south face.dat"), 2 * 1024 * 1024 + 3, 502}};
}
} // namespace s05

void TstUpdatePath::make05()
{
    const int n = 5;
    Verdict v(n, QStringLiteral("make: torrent at 35 % (its folder goes away)"));
    Rig rig(n, true);
    REQ(v, rig.up(600 * 1024), QStringLiteral("the program did not start"));
    TorrentCase c;
    QString why;
    REQ(v, newTorrent(rig, n, QStringLiteral("glacier"), s05::top, s05::files(), c, &why), why);
    REQ(v, QTest::qWaitFor([&] { return rig.be()->snapshot(c.tid).totalDone >= c.total() * 35 / 100; }, 120000), QStringLiteral("not at 35 %: ") + describe(rig.row(c.id)));
    c.seed.reset();
    QTest::qWait(2500);
    const TransferInfo t = rig.row(c.id);
    const TorrentSnapshot s = rig.be()->snapshot(c.tid);
    QJsonObject m;
    m[QStringLiteral("id")] = c.id;
    m[QStringLiteral("tid")] = c.tid;
    m[QStringLiteral("torrentFile")] = c.tfile;
    m[QStringLiteral("files")] = filesJson(c.files);
    m[QStringLiteral("pieceLength")] = s.pieceLength;
    m[QStringLiteral("wantedBytes")] = double(c.total());
    m[QStringLiteral("btDone")] = double(s.totalDone);
    m[QStringLiteral("savePath")] = s.savePath;
    m[QStringLiteral("row")] = rowJson(t);
    saveManifest(n, m);
    v.note(QStringLiteral("left at %1 of %2 bytes in %3; %4").arg(s.totalDone).arg(c.total()).arg(s.savePath, describe(t)));
    rig.quit();
}

void TstUpdatePath::check05()
{
    const int n = 5;
    Verdict v(n, QStringLiteral("torrent whose folder is away at the start, back at the next"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("id")).toString(), tid = m.value(QStringLiteral("tid")).toString();
    const QList<GenFile> files = filesFrom(m.value(QStringLiteral("files")).toArray());
    const qint64 btDone = qint64(m.value(QStringLiteral("btDone")).toDouble());
    const qint64 total = qint64(m.value(QStringLiteral("wantedBytes")).toDouble());
    const int L = m.value(QStringLiteral("pieceLength")).toInt();
    const QString save = m.value(QStringLiteral("savePath")).toString();   // the incoming folder: the "drive"
    const QString away = save + QStringLiteral(".away");
    REQ(v, QDir().rename(save, away), QStringLiteral("could not take the folder away"));
    {   // the start without the drive
        Rig rig(n, false);
        REQ(v, rig.up(), QStringLiteral("the program did not start"));
        REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone while the folder was away: ") + rig.rows());
        QTest::qWait(8000);
        const TransferInfo t = rig.row(id);
        const TorrentSnapshot s = rig.be()->snapshot(tid);
        v.note(QStringLiteral("folder away: %1; libtorrent %2 of %3 (in the session %4, paused %5)").arg(describe(t)).arg(s.totalDone).arg(total).arg(!s.id.isEmpty()).arg(s.paused));
        v.check(!finishedState(t.state), QStringLiteral("finished while its folder was away: ") + describe(t));
        rig.quit();
    }
    if (QFileInfo::exists(save)) {   // something made the folder again at the drive's place
        const QStringList made = listing(save);
        v.check(made.isEmpty(), QStringLiteral("files were made at the place of the missing folder: ") + made.join(QLatin1Char(',')));
        v.note(QStringLiteral("the folder was made again at the drive's place (%1 files)").arg(made.size()));
        QDir(save).removeRecursively();
    }
    REQ(v, QDir().rename(away, save), QStringLiteral("could not bring the folder back"));
    Rig rig(n, false);   // the drive is back
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone: ") + rig.rows());
    (void)QTest::qWaitFor([&] { return rig.be()->snapshot(tid).totalDone >= btDone; }, 15000);
    QTest::qWait(2000);
    {
        const TransferInfo t = rig.row(id);
        const TorrentSnapshot s = rig.be()->snapshot(tid);
        v.note(QStringLiteral("folder back: %1, libtorrent %2 of %3").arg(describe(t)).arg(s.totalDone).arg(total));
        v.check(stateClass(t.state) == QLatin1String("running"), QStringLiteral("not running once its folder is back: ") + describe(t));
        v.check(s.totalDone >= btDone, QStringLiteral("verified bytes lost: libtorrent holds %1 once the folder is back, held %2 at the stop").arg(s.totalDone).arg(btDone));
    }
    if (!progress()) return;
    QString why;
    auto seed = seeder(n, tid, m.value(QStringLiteral("torrentFile")).toString(), &why);
    REQ(v, seed, why);
    rig.node->ctl->addPeer(tid, seed->endpoint());
    REQ(v, QTest::qWaitFor([&] { return finishedState(rig.row(id).state); }, 180000), QStringLiteral("did not complete: ") + describe(rig.row(id)));
    const qint64 served = uploadedBy(seed.get(), tid);
    v.check(served <= total - btDone + 2LL * L, QStringLiteral("fetched again: the seed served %1 bytes, %2 were missing").arg(served).arg(total - btDone));
    v.note(QStringLiteral("the seed served %1 bytes for %2 missing").arg(served).arg(total - btDone));
    const QStringList diff = differences(save, files, {0, 1});
    v.check(diff.isEmpty(), QStringLiteral("files not identical: ") + diff.join(QStringLiteral(", ")));
    rig.quit();
}

// =================================================================== 6. an eD2k part file: verified parts, unverified bytes
namespace s06 {
constexpr qint64 P = hash::Ed2kHasher::PartSize;
QByteArray data() { return randomBytes(2 * P + 54321, 601); }
const QString uri = QStringLiteral("ed2k://upd-s06");
SourceConfig source(bool stall)
{
    SourceConfig c;
    c.data = data();
    c.bytesPerSec = 4 << 20;
    if (stall) {
        c.stallAfterBytes = true;
        c.stallAt = P + 3 * 1024 * 1024 + 777;
    }
    return c;
}
} // namespace s06

void TstUpdatePath::make06()
{
    const int n = 6;
    Verdict v(n, QStringLiteral("make: eD2k part file with a verified part and unverified bytes"));
    Rig rig(n, true);
    TestPlugin *ed = ed2kNet(rig);
    const QByteArray data = s06::data();
    ed->hashSetOnFind << qMakePair(s06::P, ed2kParts(data));
    const SearchSource src = ed->addSource(s06::uri, s06::source(true), QStringLiteral("30.0.0.6:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    const QString id = rig.engine()->download(ed2kRequest(QStringLiteral("Tidal Survey.bin"), data, src));
    REQ(v, !id.isEmpty(), QStringLiteral("no download"));
    REQ(v, QTest::qWaitFor([&] { return ed->served(s06::uri) >= s06::source(true).stallAt; }, 60000), QStringLiteral("the source did not serve: ") + describe(rig.row(id)));
    QTest::qWait(2500);
    const QVariantMap d = rig.engine()->debugInfo(id);
    const TransferInfo t = rig.row(id);
    const qint64 verified = d.value(QStringLiteral("verified")).toLongLong(), written = d.value(QStringLiteral("writtenBytes")).toLongLong();
    QJsonObject m;
    m[QStringLiteral("id")] = id;
    m[QStringLiteral("verified")] = double(verified);
    m[QStringLiteral("written")] = double(written);
    m[QStringLiteral("row")] = rowJson(t);
    saveManifest(n, m);
    v.note(QStringLiteral("verified %1, written %2 of %3; %4").arg(verified).arg(written).arg(data.size()).arg(describe(t)));
    v.check(verified >= s06::P && written > verified + 1024 * 1024, QStringLiteral("not the wanted mix of verified and unverified bytes"));
    rig.quit();
}

void TstUpdatePath::check06()
{
    const int n = 6;
    Verdict v(n, QStringLiteral("eD2k part file with a verified part and unverified bytes"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("id")).toString();
    const qint64 verified = qint64(m.value(QStringLiteral("verified")).toDouble()), written = qint64(m.value(QStringLiteral("written")).toDouble());
    const QJsonObject was = m.value(QStringLiteral("row")).toObject();
    Rig rig(n, false);
    TestPlugin *ed = ed2kNet(rig);
    const QByteArray data = s06::data();
    ed->hashSetOnFind << qMakePair(s06::P, ed2kParts(data));
    SourceConfig c = s06::source(false);
    c.openDelayMs = progress() ? 5000 : 3600000;   // what was restored is looked at before the source serves
    ed->onFind = {ed->addSource(s06::uri, c, QStringLiteral("30.0.0.6:4662"))};
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone: ") + rig.rows());
    QTest::qWait(2500);
    {
        const QVariantMap d = rig.engine()->debugInfo(id);
        const TransferInfo t = rig.row(id);
        const qint64 ver = d.value(QStringLiteral("verified")).toLongLong(), wr = d.value(QStringLiteral("writtenBytes")).toLongLong();
        v.note(QStringLiteral("restored: verified %1, written %2; %3").arg(ver).arg(wr).arg(describe(t)));
        v.check(stateClass(t.state) == was.value(QStringLiteral("class")).toString(),
                QStringLiteral("state %1 (%2), was %3 (%4)").arg(stateClass(t.state), QString(t.statusText), was.value(QStringLiteral("class")).toString(),
                                                                 was.value(QStringLiteral("status")).toString()));
        v.check(ver >= verified, QStringLiteral("verified bytes lost: %1, %2 at the stop").arg(ver).arg(verified));
        v.check(t.done >= qint64(was.value(QStringLiteral("done")).toDouble()), QStringLiteral("the row shows %1 bytes, %2 at the stop").arg(t.done).arg(qint64(was.value(QStringLiteral("done")).toDouble())));
        v.check(wr >= written, QStringLiteral("held (unverified) bytes lost: %1 written, %2 at the stop").arg(wr).arg(written));
    }
    if (!progress()) return;
    REQ(v, QTest::qWaitFor([&] { return rig.row(id).state == TransferState::Completed; }, 180000), QStringLiteral("did not complete: ") + describe(rig.row(id)));
    const qint64 served = ed->served(s06::uri);
    v.note(QStringLiteral("the source served %1 bytes for %2 not held (%3 not verified)").arg(served).arg(data.size() - written).arg(data.size() - verified));
    v.check(served <= data.size() - verified, QStringLiteral("verified bytes fetched again: %1 served, %2 were not verified").arg(served).arg(data.size() - verified));
    v.check(served <= data.size() - written + 512 * 1024, QStringLiteral("held bytes fetched again: %1 served, %2 were not held").arg(served).arg(data.size() - written));
    v.check(readFile(rig.row(id).savePath) == data, QStringLiteral("the finished file is not identical"));
    rig.quit();
}

// =================================================================== 7. a download taken over by a torrent (promotion)
namespace s07 {
constexpr qint64 P = hash::Ed2kHasher::PartSize;
const QString name = QStringLiteral("Meridian Tapes.dat");
QList<GenFile> files() { return {{name, 3 * P + 777, 701}}; }
const QString uri = QStringLiteral("ed2k://upd-s07");
} // namespace s07

void TstUpdatePath::make07()
{
    const int n = 7;
    Verdict v(n, QStringLiteral("make: eD2k download promoted to a torrent, then at ~45 %"));
    Rig rig(n, true);
    const QList<GenFile> files = s07::files();
    const QByteArray data = contentOf(files[0]);
    const QString tfile = scenDir(n) + QStringLiteral("/swarm/meridian.torrent");
    const QString tid = makeTorrent(scenDir(n) + QStringLiteral("/swarm/content"), s07::name, files, 32768, tfile);
    REQ(v, !tid.isEmpty(), QStringLiteral("no torrent made"));
    QString why;
    auto seed = seeder(n, tid, tfile, &why);
    REQ(v, seed, why);
    TestPlugin *ed = ed2kNet(rig);
    TestPlugin *links = rig.env->addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    ed->hashSetOnFind << qMakePair(s07::P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 3 << 20;
    c.stallAfterBytes = true;   // goes silent after its first part: the torrent goes on
    c.stallAt = s07::P + 2 * 1024 * 1024;
    const SearchSource src = ed->addSource(s07::uri, c, QStringLiteral("30.0.0.7:4662"));
    REQ(v, rig.up(800 * 1024), QStringLiteral("the program did not start"));
    const DownloadRequest r = ed2kRequest(s07::name, data, src);
    const QString id = rig.engine()->download(r);
    REQ(v, !id.isEmpty(), QStringLiteral("no download"));
    REQ(v, QTest::qWaitFor([&] { return rig.row(id).done >= s07::P; }, 60000), QStringLiteral("no verified part: ") + describe(rig.row(id)));
    FileHashes all = r.hashes;
    all.btih = QByteArray::fromHex(tid.toLatin1());
    links->emitHashLinks(r.hashes, all, data.size());
    REQ(v, QTest::qWaitFor([&] { return rig.be()->torrents().contains(tid); }, 15000), QStringLiteral("the torrent was not added"));
    rig.node->ctl->addPeer(tid, seed->endpoint());
    REQ(v, QTest::qWaitFor([&] { return rig.engine()->debugInfo(id).value(QStringLiteral("store")).toString() == QLatin1String("torrent"); }, 60000),
        QStringLiteral("not promoted: ") + describe(rig.row(id)));
    REQ(v, QTest::qWaitFor([&] { return rig.be()->snapshot(tid).totalDone >= data.size() * 45 / 100; }, 120000), QStringLiteral("not at 45 %: ") + describe(rig.row(id)));
    seed.reset();
    QTest::qWait(2500);
    const TransferInfo t = rig.row(id);
    const TorrentSnapshot s = rig.be()->snapshot(tid);
    QJsonObject m;
    m[QStringLiteral("id")] = id;
    m[QStringLiteral("tid")] = tid;
    m[QStringLiteral("torrentFile")] = tfile;
    m[QStringLiteral("files")] = filesJson(files);
    m[QStringLiteral("pieceLength")] = s.pieceLength;
    m[QStringLiteral("btDone")] = double(s.totalDone);
    m[QStringLiteral("row")] = rowJson(t);
    saveManifest(n, m);
    v.note(QStringLiteral("promoted, left at %1 of %2; %3").arg(s.totalDone).arg(data.size()).arg(describe(t)));
    rig.quit();
}

// the 16 KiB blocks of `data` that a file holds right (a block of zeros in the content does not count: a hole is not data)
static QSet<qint64> rightBlocks(const QByteArray &file, const QByteArray &data)
{
    constexpr qint64 B = 16384;
    QSet<qint64> out;
    for (qint64 at = 0; at < data.size(); at += B) {
        const qint64 len = qMin(B, qint64(data.size()) - at);
        if (file.size() < at + len) break;
        if (std::memcmp(file.constData() + at, data.constData() + at, size_t(len)) == 0 && data.mid(at, len).count('\0') != len) out.insert(at);
    }
    return out;
}
// every block of `data` held right by a file of the profile's incoming and incomplete folders that has the content's size
static QSet<qint64> rightBlocksInProfile(Rig &rig, const QByteArray &data)
{
    QSet<qint64> out;
    for (const QString &dir : {QStringLiteral("/incoming"), QStringLiteral("/incomplete")})
        for (const QString &f : listing(rig.env->root + dir)) {
            const QString path = rig.env->root + dir + QLatin1Char('/') + f;
            if (QFileInfo(path).size() == data.size()) out.unite(rightBlocks(readFile(path), data));
        }
    return out;
}

void TstUpdatePath::check07()
{
    const int n = 7;
    Verdict v(n, QStringLiteral("eD2k download promoted to a torrent"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("id")).toString(), tid = m.value(QStringLiteral("tid")).toString();
    const QList<GenFile> files = filesFrom(m.value(QStringLiteral("files")).toArray());
    const QByteArray data = contentOf(files[0]);
    const qint64 btDone = qint64(m.value(QStringLiteral("btDone")).toDouble());
    const int L = m.value(QStringLiteral("pieceLength")).toInt();
    const QJsonObject was = m.value(QStringLiteral("row")).toObject();
    // [upd-618] the rule of 6.18 (its database has schema 2): a download with its own file hash that a torrent took over
    // before 6.18, when nobody proved that torrent holds the file the user chose, goes back to its own hashes: the row stays
    // as an eD2k download, the torrent is set aside for good, its data is kept unverified and counted as each unit
    // verifies. 6.17 (schema 1) keeps the torrent
    const bool rule618 = Database::latestSchemaVersion() >= 2;
    Rig rig(n, false);
    // before the start: whether the torrent's record is still there (the first 6.18 start sets it aside), and every block the
    // files of the last run held right (6.17: the torrent's file; after a 6.18 run: the part file)
    const bool torrentRecord = QFileInfo::exists(rig.env->root + QStringLiteral("/bt/torrents/") + tid + QStringLiteral(".torrent"));
    const QSet<qint64> before = rightBlocksInProfile(rig, data);
    TestPlugin *ed = ed2kNet(rig);
    rig.env->addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    ed->hashSetOnFind << qMakePair(s07::P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    if (rule618) {
        c.bytesPerSec = 4 << 20;
        c.openDelayMs = progress() ? 8000 : 3600000;   // the eD2k source serves once what was restored was looked at
        ed->onFind = {ed->addSource(s07::uri, c, QStringLiteral("30.0.0.7:4662"))};
    } else {
        c.failOpen = true;   // the eD2k source is gone: only the torrent serves
        ed->addSource(s07::uri, c, QStringLiteral("30.0.0.7:4662"));
    }
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone: ") + rig.rows());
    if (rule618) {
        if (torrentRecord) {
            const auto setAside = [&] {
                QMutexLocker l(&messages().mutex);
                for (const QString &line : std::as_const(messages().lines))
                    if (line.contains(QLatin1String("set aside for good")) && line.contains(tid.left(8))) return true;
                return false;
            };
            v.check(QTest::qWaitFor(setAside, 30000), QStringLiteral("no line that the torrent is set aside for good"));
        }
        v.check(QTest::qWaitFor([&] { return !rig.be()->torrents().contains(tid); }, 30000), QStringLiteral("the torrent is still in the session"));
        REQ(v, QTest::qWaitFor([&] { return rig.engine()->debugInfo(id).value(QStringLiteral("store")).toString() == QLatin1String("part"); }, 30000),
            QStringLiteral("not back on its part file: store %1").arg(rig.engine()->debugInfo(id).value(QStringLiteral("store")).toString()));
        QTest::qWait(2000);
        const QVariantMap d = rig.engine()->debugInfo(id);
        const TransferInfo t = rig.row(id);
        const qint64 verified = d.value(QStringLiteral("verified")).toLongLong();
        const QString judge = d.value(QStringLiteral("judge")).toString();
        const QStringList parts = partFilesOf(rig, id);
        const QString partPath = parts.isEmpty() ? QString() : rig.env->root + QStringLiteral("/incomplete/") + parts.first();
        const QSet<qint64> now = partPath.isEmpty() ? QSet<qint64>() : rightBlocks(readFile(partPath), data);
        QList<qint64> lost;
        for (qint64 b : before)
            if (!now.contains(b)) lost << b;
        std::sort(lost.begin(), lost.end());
        const qint64 held = qint64(before.size()) * 16384;
        v.note(QStringLiteral("restored: %1, judge '%2', verified %3; before the start %4 blocks of 16 KiB right (%5 bytes, libtorrent held %6), in the part file now %7")
                   .arg(describe(t), judge).arg(verified).arg(before.size()).arg(held).arg(btDone).arg(now.size()));
        v.check(judge.startsWith(QLatin1String("eD2k part hashes")), QStringLiteral("judged by '%1', not by the eD2k part hashes").arg(judge));
        v.check(!partPath.isEmpty(), QStringLiteral("no part file of the download"));
        v.check(lost.isEmpty(), QStringLiteral("%1 blocks of 16 KiB the last run held right are not in the part file (the first at %2)").arg(lost.size()).arg(lost.value(0, -1)));
        v.check(verified >= qint64(was.value(QStringLiteral("done")).toDouble()) / s07::P * s07::P,
                QStringLiteral("verified %1: less than the whole eD2k parts of the %2 bytes at the stop").arg(verified).arg(qint64(was.value(QStringLiteral("done")).toDouble())));
        if (!progress()) return;
        REQ(v, QTest::qWaitFor([&] { return finishedState(rig.row(id).state); }, 180000), QStringLiteral("did not complete: ") + describe(rig.row(id)));
        const qint64 served = ed->served(s07::uri);
        // what is fetched again is noted, not judged: the kept bytes count only in a unit of the eD2k hashes they fill whole
        // (the torrent's file is held as a whole, a unit with a hole fails at once and is fetched again in full)
        v.note(QStringLiteral("the eD2k source served %1 bytes: %2 were not held right, %3 not verified at the start; kept bytes fetched again: %4")
                   .arg(served).arg(data.size() - held).arg(data.size() - verified).arg(qMax<qint64>(0, served - (data.size() - held))));
        v.check(served <= data.size() - verified, QStringLiteral("verified bytes fetched again: %1 served, %2 were not verified").arg(served).arg(data.size() - verified));
        v.check(readFile(rig.row(id).savePath) == data, QStringLiteral("the finished file is not identical: ") + rig.row(id).savePath);
        rig.quit();
        return;
    }
    REQ(v, QTest::qWaitFor([&] { return rig.be()->snapshot(tid).hasMetadata; }, 30000), QStringLiteral("the torrent is not in the session"));
    (void)QTest::qWaitFor([&] { return rig.be()->snapshot(tid).totalDone >= btDone; }, 10000);
    QTest::qWait(2000);
    {
        const TransferInfo t = rig.row(id);
        const TorrentSnapshot s = rig.be()->snapshot(tid);
        v.note(QStringLiteral("restored: %1, store %2, libtorrent %3 of %4").arg(describe(t), rig.engine()->debugInfo(id).value(QStringLiteral("store")).toString()).arg(s.totalDone).arg(data.size()));
        v.check(rig.engine()->debugInfo(id).value(QStringLiteral("store")).toString() == QLatin1String("torrent"), QStringLiteral("no longer on its torrent"));
        v.check(stateClass(t.state) == was.value(QStringLiteral("class")).toString(), QStringLiteral("state %1 (%2), was %3").arg(stateClass(t.state), QString(t.statusText), was.value(QStringLiteral("class")).toString()));
        v.check(s.totalDone >= btDone, QStringLiteral("verified bytes lost: libtorrent holds %1, held %2 at the stop").arg(s.totalDone).arg(btDone));
        v.check(t.done >= qint64(was.value(QStringLiteral("done")).toDouble()), QStringLiteral("the row shows %1 bytes, %2 at the stop").arg(t.done).arg(qint64(was.value(QStringLiteral("done")).toDouble())));
    }
    if (!progress()) return;
    QString why;
    auto seed = seeder(n, tid, m.value(QStringLiteral("torrentFile")).toString(), &why);
    REQ(v, seed, why);
    rig.node->ctl->addPeer(tid, seed->endpoint());
    REQ(v, QTest::qWaitFor([&] { return finishedState(rig.row(id).state); }, 180000), QStringLiteral("did not complete: ") + describe(rig.row(id)));
    const qint64 served = uploadedBy(seed.get(), tid);
    v.check(served <= data.size() - btDone + 4LL * L, QStringLiteral("fetched again: the seed served %1 bytes, %2 were missing").arg(served).arg(data.size() - btDone));
    v.note(QStringLiteral("the seed served %1 bytes for %2 missing").arg(served).arg(data.size() - btDone));
    v.check(readFile(rig.row(id).savePath) == data, QStringLiteral("the finished file is not identical: ") + rig.row(id).savePath);
    rig.quit();
}

// =================================================================== 8. removed (keep / delete) shortly before the stop
namespace s08 {
constexpr qint64 P = hash::Ed2kHasher::PartSize;
QByteArray keepPart() { return randomBytes(3 * 1024 * 1024 + 81, 801); }
QByteArray deletePart() { return randomBytes(3 * 1024 * 1024 + 82, 802); }
SourceConfig stalled(const QByteArray &d)
{
    SourceConfig c;
    c.data = d;
    c.bytesPerSec = 2 << 20;
    c.stallAfterBytes = true;
    c.stallAt = 1536 * 1024;
    return c;
}
} // namespace s08

void TstUpdatePath::make08()
{
    const int n = 8;
    Verdict v(n, QStringLiteral("make: torrent + part file removed with keep, torrent + part file with delete, just before the stop"));
    Rig rig(n, true);
    TestPlugin *ed = ed2kNet(rig);
    const SearchSource sk = ed->addSource(QStringLiteral("ed2k://upd-s08-keep"), s08::stalled(s08::keepPart()), QStringLiteral("30.0.0.8:4662"));
    const SearchSource sd = ed->addSource(QStringLiteral("ed2k://upd-s08-delete"), s08::stalled(s08::deletePart()), QStringLiteral("30.0.0.9:4662"));
    REQ(v, rig.up(800 * 1024), QStringLiteral("the program did not start"));
    TorrentCase a, b;
    QString why;
    REQ(v, newTorrent(rig, n, QStringLiteral("keep"), QStringLiteral("Keep Me Notes.dat"), {{QStringLiteral("Keep Me Notes.dat"), 3 * 1024 * 1024 + 5, 811}}, a, &why), why);
    REQ(v, newTorrent(rig, n, QStringLiteral("delete"), QStringLiteral("Delete Me Notes.dat"), {{QStringLiteral("Delete Me Notes.dat"), 3 * 1024 * 1024 + 6, 812}}, b, &why), why);
    const QString ek = rig.engine()->download(ed2kRequest(QStringLiteral("Keep Part.bin"), s08::keepPart(), sk));
    const QString edl = rig.engine()->download(ed2kRequest(QStringLiteral("Delete Part.bin"), s08::deletePart(), sd));
    // each torrent's seed goes once it has a third (the two share one rate limit: one alone could finish meanwhile)
    REQ(v, QTest::qWaitFor([&] {
            if (a.seed && rig.be()->snapshot(a.tid).totalDone >= a.total() / 3) a.seed.reset();
            if (b.seed && rig.be()->snapshot(b.tid).totalDone >= b.total() / 3) b.seed.reset();
            return !a.seed && !b.seed && ed->served(QStringLiteral("ed2k://upd-s08-keep")) >= 1536 * 1024 && ed->served(QStringLiteral("ed2k://upd-s08-delete")) >= 1536 * 1024; }, 120000),
        QStringLiteral("not far enough: ") + rig.rows());
    QTest::qWait(2000);
    REQ(v, stateClass(rig.row(a.id).state) != QLatin1String("finished") && stateClass(rig.row(b.id).state) != QLatin1String("finished"),
        QStringLiteral("a torrent finished before its removal (the scenario needs partial ones): ") + rig.rows());
    const QString in = rig.env->root + QStringLiteral("/incoming"), part = rig.env->root + QStringLiteral("/incomplete");
    QJsonObject m;
    m[QStringLiteral("keepTorrent")] = QJsonObject{{QStringLiteral("id"), a.id}, {QStringLiteral("tid"), a.tid}, {QStringLiteral("file"), rig.be()->snapshot(a.tid).savePath + QStringLiteral("/Keep Me Notes.dat")},
                                                   {QStringLiteral("torrentFile"), a.tfile}};
    m[QStringLiteral("deleteTorrent")] = QJsonObject{{QStringLiteral("id"), b.id}, {QStringLiteral("tid"), b.tid}, {QStringLiteral("file"), rig.be()->snapshot(b.tid).savePath + QStringLiteral("/Delete Me Notes.dat")},
                                                     {QStringLiteral("torrentFile"), b.tfile}};
    m[QStringLiteral("keepPart")] = QJsonObject{{QStringLiteral("id"), ek}, {QStringLiteral("parts"), QJsonArray::fromStringList(partFilesOf(rig, ek))}};
    m[QStringLiteral("deletePart")] = QJsonObject{{QStringLiteral("id"), edl}, {QStringLiteral("parts"), QJsonArray::fromStringList(partFilesOf(rig, edl))}};
    m[QStringLiteral("before")] = QJsonArray::fromStringList(listing(in) + listing(part));
    rig.engine()->removeDownload(a.id, FileRemoval::Keep);
    rig.engine()->removeDownload(ek, FileRemoval::Keep);
    rig.engine()->removeDownload(b.id, FileRemoval::Delete);
    rig.engine()->removeDownload(edl, FileRemoval::Delete);
    QTest::qWait(150);   // the user quits right after
    rig.quit();
    m[QStringLiteral("after")] = QJsonArray::fromStringList(listing(in) + listing(part));
    m[QStringLiteral("pendingDeletes")] = QFileInfo::exists(rig.env->root + QStringLiteral("/pending-deletes.json"));
    saveManifest(n, m);
    v.note(QStringLiteral("at the stop: %1; pending-deletes.json %2").arg(listing(in).join(QLatin1Char(',')) + QLatin1Char(';') + listing(part).join(QLatin1Char(',')),
                                                                          m.value(QStringLiteral("pendingDeletes")).toBool() ? QStringLiteral("there") : QStringLiteral("not there")));
}

void TstUpdatePath::check08()
{
    const int n = 8;
    Verdict v(n, QStringLiteral("removed with keep / with delete just before the stop"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QJsonObject a = m.value(QStringLiteral("keepTorrent")).toObject(), b = m.value(QStringLiteral("deleteTorrent")).toObject();
    const QJsonObject ek = m.value(QStringLiteral("keepPart")).toObject(), edl = m.value(QStringLiteral("deletePart")).toObject();
    const QStringList ids = {a.value(QStringLiteral("id")).toString(), b.value(QStringLiteral("id")).toString(), ek.value(QStringLiteral("id")).toString(), edl.value(QStringLiteral("id")).toString()};
    Rig rig(n, false);
    TestPlugin *ed = ed2kNet(rig);
    ed->addSource(QStringLiteral("ed2k://upd-s08-keep"), s08::stalled(s08::keepPart()), QStringLiteral("30.0.0.8:4662"));
    ed->addSource(QStringLiteral("ed2k://upd-s08-delete"), s08::stalled(s08::deletePart()), QStringLiteral("30.0.0.9:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    QSignalSpy told(rig.engine(), &TransferService::downloadFilesDeleted);   // what the user is told of the delete
    const QString in = rig.env->root + QStringLiteral("/incoming"), part = rig.env->root + QStringLiteral("/incomplete");
    const QString deleted = b.value(QStringLiteral("file")).toString();
    (void)QTest::qWaitFor([&] { return !QFileInfo::exists(deleted) && !QFileInfo::exists(rig.env->root + QStringLiteral("/pending-deletes.json")); }, 20000);
    QTest::qWait(2000);
    for (const QList<QVariant> &t : std::as_const(told))
        v.note(QStringLiteral("told: delete of %1: deleted [%2] not deleted [%3] because [%4]")
                   .arg(t.value(1).toString(), t.value(3).toStringList().join(QLatin1Char(',')), t.value(4).toStringList().join(QLatin1Char(',')),
                        t.value(5).toStringList().join(QLatin1Char(','))));
    v.note(QStringLiteral("pending-deletes.json now: ") + QString::fromUtf8(readFile(rig.env->root + QStringLiteral("/pending-deletes.json"))).simplified().left(600));
    v.check(rig.engine()->downloads().isEmpty(), QStringLiteral("rows came back: ") + rig.rows());
    QStringList kept;
    for (const TransferInfo &k : rig.engine()->keptDownloads()) kept << k.id;
    v.check(kept.contains(ids[0]), QStringLiteral("the torrent removed with keep is not among the kept downloads"));
    v.check(kept.contains(ids[2]), QStringLiteral("the part file removed with keep is not among the kept downloads"));
    v.check(!kept.contains(ids[1]) && !kept.contains(ids[3]), QStringLiteral("a deleted download is among the kept downloads"));
    v.check(!rig.be()->torrents().contains(a.value(QStringLiteral("tid")).toString()), QStringLiteral("the torrent removed with keep is in the session"));
    v.check(!rig.be()->torrents().contains(b.value(QStringLiteral("tid")).toString()), QStringLiteral("the deleted torrent is in the session"));
    v.check(QFileInfo::exists(a.value(QStringLiteral("file")).toString()), QStringLiteral("the kept torrent's file is gone"));
    for (const QJsonValue &p : ek.value(QStringLiteral("parts")).toArray())
        v.check(QFileInfo::exists(part + QLatin1Char('/') + p.toString()), QStringLiteral("the kept part file is gone: ") + p.toString());
    v.check(!QFileInfo::exists(deleted), QStringLiteral("the deleted torrent's file is still there"));
    for (const QJsonValue &p : edl.value(QStringLiteral("parts")).toArray())
        v.check(!QFileInfo::exists(part + QLatin1Char('/') + p.toString()), QStringLiteral("the deleted part file is still there: ") + p.toString());
    const QStringList before = m.value(QStringLiteral("before")).toVariant().toStringList();
    QStringList now = listing(in) + listing(part), fresh;
    for (const QString &f : now)
        if (!before.contains(f)) fresh << f;
    v.check(fresh.isEmpty(), QStringLiteral("new files: ") + fresh.join(QLatin1Char(',')));
    v.note(QStringLiteral("now: %1; kept downloads %2").arg(now.join(QLatin1Char(','))).arg(kept.size()));
    // the swarms come back: nothing removed fetches a byte
    QString why;
    auto sa = seeder(n, a.value(QStringLiteral("tid")).toString(), a.value(QStringLiteral("torrentFile")).toString(), &why, QStringLiteral("seed-keep"));
    REQ(v, sa, why);
    auto sb = seeder(n, b.value(QStringLiteral("tid")).toString(), b.value(QStringLiteral("torrentFile")).toString(), &why, QStringLiteral("seed-delete"));
    REQ(v, sb, why);
    rig.node->ctl->addPeer(a.value(QStringLiteral("tid")).toString(), sa->endpoint());
    rig.node->ctl->addPeer(b.value(QStringLiteral("tid")).toString(), sb->endpoint());
    QTest::qWait(5000);
    v.check(uploadedBy(sa.get(), a.value(QStringLiteral("tid")).toString()) == 0 && uploadedBy(sb.get(), b.value(QStringLiteral("tid")).toString()) == 0,
            QStringLiteral("a removed torrent fetched bytes"));
    v.check(ed->served(QStringLiteral("ed2k://upd-s08-keep")) == 0 && ed->served(QStringLiteral("ed2k://upd-s08-delete")) == 0, QStringLiteral("a removed part file fetched bytes"));
    v.check(rig.engine()->downloads().isEmpty(), QStringLiteral("rows came back: ") + rig.rows());
    rig.quit();
}

// =================================================================== 9. queued, never started
namespace s09 {
QByteArray running() { return randomBytes(3 * 1024 * 1024 + 91, 901); }
QByteArray waiting() { return randomBytes(2 * 1024 * 1024 + 92, 902); }
SourceConfig runningSource()
{
    SourceConfig c;
    c.data = running();
    c.bytesPerSec = 1 << 20;
    c.stallAfterBytes = true;
    c.stallAt = 1024 * 1024;
    return c;
}
SourceConfig waitingSource()
{
    SourceConfig c;
    c.data = waiting();
    c.bytesPerSec = 4 << 20;
    return c;
}
} // namespace s09

void TstUpdatePath::make09()
{
    const int n = 9;
    Verdict v(n, QStringLiteral("make: a download queued behind the one slot, never started"));
    Rig rig(n, true);
    rig.env->settings.setValue(QString(keys::transfers::MaxDownloads), 1);
    TestPlugin *ed = ed2kNet(rig);
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://upd-s09-running"), s09::runningSource(), QStringLiteral("30.0.0.10:4662"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://upd-s09-waiting"), s09::waitingSource(), QStringLiteral("30.0.0.11:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    const QString ida = rig.engine()->download(ed2kRequest(QStringLiteral("Slot Holder.bin"), s09::running(), sa));
    const QString idb = rig.engine()->download(ed2kRequest(QStringLiteral("Waiting Turn.bin"), s09::waiting(), sb));
    REQ(v, !ida.isEmpty() && !idb.isEmpty(), QStringLiteral("no downloads"));
    QTest::qWait(3000);
    const TransferInfo b = rig.row(idb);
    v.check(b.state == TransferState::Queued && b.done == 0 && ed->served(QStringLiteral("ed2k://upd-s09-waiting")) == 0, QStringLiteral("not queued in 6.17: ") + describe(b));
    QJsonObject m;
    m[QStringLiteral("running")] = rowJson(rig.row(ida));
    m[QStringLiteral("waiting")] = rowJson(b);
    m[QStringLiteral("waitingParts")] = QJsonArray::fromStringList(partFilesOf(rig, idb));
    saveManifest(n, m);
    v.note(QStringLiteral("%1; %2").arg(describe(rig.row(ida)), describe(b)));
    rig.quit();
}

void TstUpdatePath::check09()
{
    const int n = 9;
    Verdict v(n, QStringLiteral("a download queued behind the one slot, never started"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString ida = m.value(QStringLiteral("running")).toObject().value(QStringLiteral("id")).toString();
    const QString idb = m.value(QStringLiteral("waiting")).toObject().value(QStringLiteral("id")).toString();
    Rig rig(n, false);
    rig.env->settings.setValue(QString(keys::transfers::MaxDownloads), 1);   // the user's setting (the program keeps it)
    TestPlugin *ed = ed2kNet(rig);
    ed->addSource(QStringLiteral("ed2k://upd-s09-running"), s09::runningSource(), QStringLiteral("30.0.0.10:4662"));
    ed->addSource(QStringLiteral("ed2k://upd-s09-waiting"), s09::waitingSource(), QStringLiteral("30.0.0.11:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(ida) && rig.hasRow(idb); }, 20000), QStringLiteral("a row is gone: ") + rig.rows());
    QTest::qWait(3000);
    const TransferInfo a = rig.row(ida), b = rig.row(idb);
    v.note(QStringLiteral("restored: %1; %2").arg(describe(a), describe(b)));
    v.check(stateClass(a.state) == QLatin1String("running"), QStringLiteral("the one in the slot does not run: ") + describe(a));
    v.check(b.state == TransferState::Queued && b.done == 0, QStringLiteral("the queued one is not queued: ") + describe(b));
    v.check(ed->served(QStringLiteral("ed2k://upd-s09-waiting")) == 0, QStringLiteral("the queued one fetched bytes"));
    v.check(partFilesOf(rig, idb).isEmpty(), QStringLiteral("the queued one has a part file: ") + partFilesOf(rig, idb).join(QLatin1Char(',')));
    if (!progress()) return;
    rig.env->settings.setValue(QString(keys::transfers::MaxDownloads), 2);   // a second slot: it starts
    REQ(v, QTest::qWaitFor([&] { return rig.row(idb).state == TransferState::Completed; }, 120000), QStringLiteral("did not complete with a slot: ") + describe(rig.row(idb)));
    v.check(readFile(rig.row(idb).savePath) == s09::waiting(), QStringLiteral("the finished file is not identical"));
    v.check(ed->served(QStringLiteral("ed2k://upd-s09-waiting")) <= s09::waiting().size() + 256 * 1024, QStringLiteral("fetched more than the file"));
    rig.quit();
}

// =================================================================== 10. a download in the Error state
namespace s10 {
QByteArray data() { return randomBytes(2000000, 1001); }
SourceConfig fake()
{
    SourceConfig c;
    c.data = randomBytes(2000000, 1002);   // another file under this file's hashes
    return c;
}
} // namespace s10

void TstUpdatePath::make10()
{
    const int n = 10;
    Verdict v(n, QStringLiteral("make: a download in Error (every source sent the wrong file)"));
    Rig rig(n, true);
    TestPlugin *ed = ed2kNet(rig);
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://upd-s10-fake"), s10::fake(), QStringLiteral("40.0.0.10:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    const QString id = rig.engine()->download(ed2kRequest(QStringLiteral("Wrong Twin.iso"), s10::data(), s));
    REQ(v, QTest::qWaitFor([&] { return rig.row(id).state == TransferState::Error; }, 30000), QStringLiteral("no Error: ") + describe(rig.row(id)));
    QTest::qWait(1000);
    QJsonObject m;
    m[QStringLiteral("row")] = rowJson(rig.row(id));
    saveManifest(n, m);
    v.note(describe(rig.row(id)));
    rig.quit();
}

void TstUpdatePath::check10()
{
    const int n = 10;
    Verdict v(n, QStringLiteral("a download in Error"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QJsonObject was = m.value(QStringLiteral("row")).toObject();
    const QString id = was.value(QStringLiteral("id")).toString();
    Rig rig(n, false);
    TestPlugin *ed = ed2kNet(rig);
    ed->addSource(QStringLiteral("ed2k://upd-s10-fake"), s10::fake(), QStringLiteral("40.0.0.10:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone: ") + rig.rows());
    QTest::qWait(5000);
    const TransferInfo t = rig.row(id);
    v.note(QStringLiteral("restored: ") + describe(t));
    v.check(t.state == TransferState::Error, QStringLiteral("no longer in Error: %1 (was %2)").arg(describe(t), was.value(QStringLiteral("status")).toString()));
    v.check(QString(t.statusText).section(QLatin1Char(':'), 0, 0) == was.value(QStringLiteral("status")).toString().section(QLatin1Char(':'), 0, 0),
            QStringLiteral("another error: '%1', was '%2'").arg(QString(t.statusText), was.value(QStringLiteral("status")).toString()));
    v.check(ed->served(QStringLiteral("ed2k://upd-s10-fake")) == 0, QStringLiteral("the banned source was asked again (%1 bytes)").arg(ed->served(QStringLiteral("ed2k://upd-s10-fake"))));
    v.check(listing(rig.env->root + QStringLiteral("/incoming")).isEmpty(), QStringLiteral("a file appeared in incoming"));
    rig.quit();
}

// =================================================================== 11. a stream leftover (Play)
namespace s11 {
QByteArray data() { return randomBytes(6 * 1024 * 1024 + 111, 1101); }
const QString uri = QStringLiteral("ed2k://upd-s11");
SourceConfig source()
{
    SourceConfig c;
    c.data = data();
    c.bytesPerSec = 2 << 20;
    return c;
}
} // namespace s11

void TstUpdatePath::make11()
{
    const int n = 11;
    Verdict v(n, QStringLiteral("make: a stream (Play) in the middle at the stop"));
    Rig rig(n, true);
    TestPlugin *ed = ed2kNet(rig);
    const SearchSource s = ed->addSource(s11::uri, s11::source(), QStringLiteral("30.0.0.11:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    rig.engine()->setNextStream(-1, rig.engine()->streamCacheRoot());
    const QString id = rig.engine()->download(ed2kRequest(QStringLiteral("Evening Reel.mkv"), s11::data(), s));
    rig.engine()->clearNextStream();
    REQ(v, !id.isEmpty() && rig.engine()->downloadObject(id), QStringLiteral("no stream"));
    rig.engine()->downloadObject(id)->setStreamReads({{0, 1 << 20, 4 << 20, true}});
    REQ(v, QTest::qWaitFor([&] { return rig.engine()->downloadObject(id) && rig.engine()->downloadObject(id)->streamDiskBytes() >= (2 << 20); }, 30000),
        QStringLiteral("the stream holds nothing: ") + describe(rig.row(id)));
    const QString cache = rig.engine()->streamCacheRoot();
    QJsonObject m;
    m[QStringLiteral("id")] = id;
    m[QStringLiteral("cache")] = cache;
    saveManifest(n, m);
    rig.quit();
    v.note(QStringLiteral("left in %1: %2").arg(cache, listing(cache).join(QLatin1Char(','))));
}

void TstUpdatePath::check11()
{
    const int n = 11;
    Verdict v(n, QStringLiteral("a stream (Play) left from the last run"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("id")).toString(), cache = m.value(QStringLiteral("cache")).toString();
    const QStringList before = listing(cache);
    Rig rig(n, false);
    TestPlugin *ed = ed2kNet(rig);
    ed->addSource(s11::uri, s11::source(), QStringLiteral("30.0.0.11:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    QTest::qWait(12000);   // the stream service looks at the caches at its start
    v.note(QStringLiteral("before the start: %1; now: %2").arg(before.join(QLatin1Char(',')), listing(cache).join(QLatin1Char(','))));
    v.check(!rig.hasRow(id) && rig.engine()->downloads().isEmpty(), QStringLiteral("a row came back: ") + rig.rows());
    v.check(ed->served(s11::uri) == 0, QStringLiteral("the stream's source was asked again (%1 bytes)").arg(ed->served(s11::uri)));
    v.check(listing(rig.env->root + QStringLiteral("/incoming")).isEmpty(), QStringLiteral("a file appeared in incoming"));
    QStringList fresh;
    for (const QString &f : listing(cache))
        if (!before.contains(f)) fresh << f;
    v.check(fresh.isEmpty(), QStringLiteral("new files in the stream caches: ") + fresh.join(QLatin1Char(',')));
    rig.quit();
}

// =================================================================== 12-14. the end of a download cut by the stop
namespace s12 {
QByteArray data(int n) { return randomBytes(3 * 1024 * 1024 + 120 + n, 1200 + n); }
QString name(int n) { return QStringLiteral("Last Light %1.bin").arg(n); }
QString uri(int n) { return QStringLiteral("ed2k://upd-s%1").arg(n); }
SourceConfig source(int n)
{
    SourceConfig c;
    c.data = data(n);
    c.bytesPerSec = 8 << 20;
    return c;
}
// how: 12 the quit during the final check; 13 "Close now" during the move; 14 no quit at all during the final check
void make(int n, Verdict &v)
{
    Hold hold(n == 13 ? QStringLiteral("move") : QStringLiteral("final check"));
    Rig rig(n, true);
    rig.env->settings.setValue(QString(keys::transfers::VerifyCompleted), true);
    TestPlugin *ed = ed2kNet(rig);
    const SearchSource s = ed->addSource(uri(n), source(n), QStringLiteral("30.0.0.12:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    const QString id = rig.engine()->download(ed2kRequest(name(n), data(n), s, 3));
    REQ(v, QTest::qWaitFor([&] { return hold.entered.load(); }, 60000), QStringLiteral("never reached its ") + hold.step + QStringLiteral(": ") + describe(rig.row(id)));
    const TransferInfo t = rig.row(id);
    QJsonObject m;
    m[QStringLiteral("row")] = rowJson(t);
    m[QStringLiteral("incomingBefore")] = QJsonArray::fromStringList(listing(rig.env->root + QStringLiteral("/incoming")));
    if (n == 13) {
        rig.engine()->beginShutdown();
        rig.engine()->closeNow();
        rig.engine()->shutdown();
        hold.release = true;
        rig.quit();
    } else if (n == 14) {
        hold.release = true;
        rig.kill();
    } else {
        rig.quit();   // the quit's cancel lets the held check go
    }
    m[QStringLiteral("incomingAfter")] = QJsonArray::fromStringList(listing(rig.env->root + QStringLiteral("/incoming")));
    m[QStringLiteral("incompleteAfter")] = QJsonArray::fromStringList(listing(rig.env->root + QStringLiteral("/incomplete")));
    saveManifest(n, m);
    v.note(QStringLiteral("stopped at %1; incoming then: %2; incomplete then: %3")
               .arg(describe(t), m.value(QStringLiteral("incomingAfter")).toVariant().toStringList().join(QLatin1Char(',')),
                    m.value(QStringLiteral("incompleteAfter")).toVariant().toStringList().join(QLatin1Char(','))));
}
void check(int n, Verdict &v)
{
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("row")).toObject().value(QStringLiteral("id")).toString();
    Rig rig(n, false);
    rig.env->settings.setValue(QString(keys::transfers::VerifyCompleted), true);
    TestPlugin *ed = ed2kNet(rig);
    ed->addSource(uri(n), source(n), QStringLiteral("30.0.0.12:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone: ") + rig.rows());
    const bool done = QTest::qWaitFor([&] { return rig.row(id).state == TransferState::Completed; }, 60000);
    const TransferInfo t = rig.row(id);
    v.note(QStringLiteral("after the start: %1 at %2").arg(describe(t), t.savePath));
    v.check(done, QStringLiteral("not completed: ") + describe(t));
    v.check(readFile(t.savePath) == data(n), QStringLiteral("the finished file is not identical: ") + t.savePath);
    const QStringList in = listing(rig.env->root + QStringLiteral("/incoming"));
    v.check(in == QStringList{name(n)}, QStringLiteral("the incoming folder holds: ") + in.join(QLatin1Char(',')));
    // the marker of the move this session made (<id>.part.moving, "<target>\n<temporary copy>\n") stays by design until
    // the next start (Download::resolveInterruptedMove) or the removal; anything else of it must be gone
    QStringList left = partFilesOf(rig, id);
    const QString marker = id + QStringLiteral(".part.moving");
    if (left.removeAll(marker) > 0) {
        const QString m = QString::fromUtf8(readFile(rig.env->root + QStringLiteral("/incomplete/") + marker));
        v.note(QStringLiteral("the marker of this session's move stays until the next start: ") + m.simplified());
        v.check(m.startsWith(t.savePath + QLatin1Char('\n')), QStringLiteral("a move marker that is not of the finished file: ") + m.simplified());
    }
    v.check(left.isEmpty(), QStringLiteral("left in the incomplete folder: ") + left.join(QLatin1Char(',')));
    v.check(ed->served(uri(n)) == 0, QStringLiteral("fetched %1 bytes again for a file whose bytes were all there").arg(ed->served(uri(n))));
    rig.quit();
}
} // namespace s12

void TstUpdatePath::make12()
{
    Verdict v(12, QStringLiteral("make: the quit during the final check"));
    s12::make(12, v);
}
void TstUpdatePath::check12()
{
    Verdict v(12, QStringLiteral("the quit came during the final check"));
    s12::check(12, v);
}
void TstUpdatePath::make13()
{
    Verdict v(13, QStringLiteral("make: Close now during the move to incoming"));
    s12::make(13, v);
}
void TstUpdatePath::check13()
{
    Verdict v(13, QStringLiteral("Close now came during the move to incoming"));
    s12::check(13, v);
}
void TstUpdatePath::make14()
{
    Verdict v(14, QStringLiteral("make: no quit (a kill) during the final check"));
    s12::make(14, v);
}
void TstUpdatePath::check14()
{
    Verdict v(14, QStringLiteral("the program was killed during the final check"));
    s12::check(14, v);
}

// =================================================================== 15. a part file's folder away at the start, back later
namespace s15 {
constexpr qint64 P = hash::Ed2kHasher::PartSize;
QByteArray data() { return randomBytes(2 * P + 999, 1501); }
const QString uri = QStringLiteral("ed2k://upd-s15");
} // namespace s15

void TstUpdatePath::make15()
{
    const int n = 15;
    Verdict v(n, QStringLiteral("make: eD2k part file with a complete unit not yet verified (no part hashes yet)"));
    Rig rig(n, true);
    TestPlugin *ed = ed2kNet(rig);   // no hash set: the units it completes wait for their check
    SourceConfig c;
    c.data = s15::data();
    c.bytesPerSec = 4 << 20;
    c.stallAfterBytes = true;
    c.stallAt = s15::P + 2 * 1024 * 1024;
    const SearchSource s = ed->addSource(s15::uri, c, QStringLiteral("30.0.0.15:4662"));
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    const QString id = rig.engine()->download(ed2kRequest(QStringLiteral("Night Ferry.bin"), s15::data(), s));
    REQ(v, QTest::qWaitFor([&] { return ed->served(s15::uri) >= c.stallAt; }, 60000), QStringLiteral("the source did not serve: ") + describe(rig.row(id)));
    QTest::qWait(2500);
    const QVariantMap d = rig.engine()->debugInfo(id);
    QJsonObject m;
    m[QStringLiteral("row")] = rowJson(rig.row(id));
    m[QStringLiteral("verified")] = double(d.value(QStringLiteral("verified")).toLongLong());
    m[QStringLiteral("written")] = double(d.value(QStringLiteral("writtenBytes")).toLongLong());
    saveManifest(n, m);
    v.note(QStringLiteral("verified %1, written %2; %3").arg(d.value(QStringLiteral("verified")).toLongLong()).arg(d.value(QStringLiteral("writtenBytes")).toLongLong()).arg(describe(rig.row(id))));
    rig.quit();
}

void TstUpdatePath::check15()
{
    const int n = 15;
    Verdict v(n, QStringLiteral("eD2k part file, its folder away at the start and back while it runs"));
    const QJsonObject m = loadManifest(n);
    REQ(v, !m.isEmpty(), QStringLiteral("no manifest"));
    const QString id = m.value(QStringLiteral("row")).toObject().value(QStringLiteral("id")).toString();
    const qint64 written = qint64(m.value(QStringLiteral("written")).toDouble());
    const QByteArray data = s15::data();
    Rig rig(n, false);
    const QString inc = rig.env->root + QStringLiteral("/incomplete"), away = inc + QStringLiteral(".away");
    REQ(v, QDir().rename(inc, away), QStringLiteral("could not take the folder away"));
    TestPlugin *ed = ed2kNet(rig);
    ed->hashSetOnFind << qMakePair(s15::P, ed2kParts(data));   // the part hashes come now
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 4 << 20;
    c.openDelayMs = progress() ? 45000 : 3600000;   // the source answers once the folder is back
    ed->onFind = {ed->addSource(s15::uri, c, QStringLiteral("30.0.0.15:4662"))};
    REQ(v, rig.up(), QStringLiteral("the program did not start"));
    REQ(v, QTest::qWaitFor([&] { return rig.hasRow(id); }, 20000), QStringLiteral("the row is gone: ") + rig.rows());
    QTest::qWait(12000);
    v.note(QStringLiteral("folder away: %1, verified %2, written %3").arg(describe(rig.row(id))).arg(rig.engine()->debugInfo(id).value(QStringLiteral("verified")).toLongLong())
               .arg(rig.engine()->debugInfo(id).value(QStringLiteral("writtenBytes")).toLongLong()));
    if (QFileInfo::exists(inc)) {   // the program made the folder again at the drive's place
        v.note(QStringLiteral("the folder was made again while away, holding: ") + listing(inc).join(QLatin1Char(',')));
        QDir().rename(inc, inc + QStringLiteral(".made-") + phase());
    }
    REQ(v, QDir().rename(away, inc), QStringLiteral("could not bring the folder back"));
    QTest::qWait(25000);   // the program looks at a missing folder every 10 s
    {
        const QVariantMap d = rig.engine()->debugInfo(id);
        const TransferInfo t = rig.row(id);
        v.note(QStringLiteral("folder back: %1, verified %2, written %3").arg(describe(t)).arg(d.value(QStringLiteral("verified")).toLongLong()).arg(d.value(QStringLiteral("writtenBytes")).toLongLong()));
        v.check(stateClass(t.state) == QLatin1String("running"), QStringLiteral("not running once its folder is back: ") + describe(t));
        v.check(d.value(QStringLiteral("writtenBytes")).toLongLong() >= written,
                QStringLiteral("held bytes lost: %1 written, %2 at the stop").arg(d.value(QStringLiteral("writtenBytes")).toLongLong()).arg(written));
    }
    if (!progress()) return;
    const bool done = QTest::qWaitFor([&] { return rig.row(id).state == TransferState::Completed; }, 120000);
    const qint64 served = ed->served(s15::uri);
    v.note(QStringLiteral("the source served %1 bytes for %2 not held").arg(served).arg(data.size() - written));
    REQ(v, done, QStringLiteral("did not complete once its folder was back and a source served: %1 (verified %2, written %3)").arg(describe(rig.row(id)))
                     .arg(rig.engine()->debugInfo(id).value(QStringLiteral("verified")).toLongLong()).arg(rig.engine()->debugInfo(id).value(QStringLiteral("writtenBytes")).toLongLong()));
    v.check(served <= data.size() - written + 512 * 1024, QStringLiteral("held bytes fetched again: %1 served, %2 were not held").arg(served).arg(data.size() - written));
    v.check(readFile(rig.row(id).savePath) == data, QStringLiteral("the finished file is not identical"));
    rig.quit();
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // the engine tests' folder of a run (engine_env.h testRoot) is <MX_UPD_DIR>/live, kept after the run
    qputenv("MX_ENGINE_TEST_DIR", qgetenv("MX_UPD_DIR"));
    qputenv("MX_ENGINE_TEST_RUN", "live");
    qputenv("MX_ENGINE_TEST_KEEP", "1");
    TstUpdatePath t;
    return QTest::qExec(&t, argc, argv);
}

#include "tst_update_path.moc"
