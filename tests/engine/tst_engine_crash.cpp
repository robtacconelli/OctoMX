// SPDX-License-Identifier: GPL-3.0-or-later
// [safe-1] No download is corrupted by closing, a kill or a power cut: crash_child downloads one
// file on a persistent profile and is stopped in the middle, again and again, in one way per test:
//   quit      the safe quit at a random moment (what the menu, the window, the tray and the update
//             install run: DownloadEngine::shutdown, then the program ends)
//   slowquit  the same while the disk is slow (MX_TEST_SLOW_WRITE_MS): writes are still pending
//   closenow  the same, and "Close now" 200 ms into the wait: what is not saved yet is not claimed
//   term      SIGTERM at a random moment (TerminateProcess on Windows: the same as kill)
//   kill      SIGKILL / TerminateProcess at a random moment
//   cut       a safe quit, then a power cut in the next run (and so on): what was written since the
//             last sync to the disk, in this run or the one before, is zeroed, then SIGKILL
//             (mx/durable_file.h; the database keeps every commit, the worst case for a record)
//   lie       a power cut every run on a disk that acknowledges syncs it did not do: the record is ahead
//             of the disk on purpose; the check after the unclean stop (Verify File) must catch it
//   movekill  (whole) the completion copy to the incoming folder (another volume) is killed
//   listkill  [i77c-618] three removals (delete, keep, delete) on a disk whose syncs take 3 s, killed while the lists
//             they write are queued or one is being written: after the restart each download is in the list, kept, or
//             deleted (its delete written down and carried out), never nowhere
//             [i77c-618] round 4: and a finished download removed as "delete", killed after the disposer removed its file
//             and before its row left the database (the window's thread busy then): after the restart it is gone, and
//             stays gone after the next
// on each store: ed2k (part file, eD2k part hashes), tth (part file, tiger tree leaves), whole
// (part file without block hashes: OctoMX / HTTP, the whole file checked at the end), torrent
// (libtorrent, a local seed) and merged (a torrent fed by a BitTorrent peer and an HTTP mirror).
// Each ends with "the finished file has the right hash". Sizes and rounds: MX_CRASH_SIZE_MB,
// MX_CRASH_ROUNDS (the defaults fit the ctest timeout; the kill loops run at least 50 rounds).
#include <QtCore/QProcess>
#include <QtCore/QRandomGenerator>
#include <QtTest/QTest>

#include <algorithm>

#include "bt_node.h"
#include "engine_env.h"

using namespace mx;
using namespace mx::etest;

namespace {
struct Outcome {
    int rounds = 0;            // stops before the download finished
    bool done = false;
    QByteArray sha1;
    QString error, path, log, doneLine;
    QString status;            // [crashlie-618] the STATUS line before DONE
    // [crashrev-618] liegone: what the start after the cut did with a finished download whose file the user deleted
    bool goneBack = false;     // its file is there again (fetched by itself)
    int checkLines = 0;        // "check after an unclean stop: verifying" lines of that start
    QString goneProgress;      // its last P line
    bool editKept = false;     // [crashlie-618] r2 lieedit: the file is as the user edited it at the end
    QString late;              // [crashrev2-618] lieskew: the LATE line (the row and its torrent 10 s after DONE)
    QString busy;              // [crashlie-618] r2m: the BUSY line before DONE
    int gapMs = -1;            // [crashlie-618] r2m lieslownote: all bytes in .. Complete in the cut run
    bool inCheck = false;      // [crashlie-618] r2m liequitcheck: the quit came while the row was checked
    QString toggled;           // [crashlie-618] r2n lieskewrestart: the TOGGLED line
    QString restart, redone;   // [btaway-618] round 8c lieeditredo: the RESTART and REDONE lines
    QString named;             // the NAMED line: kinds that may be named to others, kinds the finished file's read proved
};

struct Child {
    QProcess p;
    QStringList lines;
    QString buf;
    bool ready = false, done = false, cut = false;
    QString doneLine, errorLine, lastProgress, statusLine;
    QString busyLine, lateLine, gapLine, toggledLine;   // [crashlie-618] r2m, r2n
    QString namedLine;
    bool inCheck = false;
    // [crashwin-618] a merged child must log: rows count its lines, or hold that a line is NOT there, and with no log at all
    // the first are wrong and the second prove nothing. The ones that ran and logged nothing are counted (see run())
    bool logRead = false;
    int logLines = 0;
    static inline QStringList silent;
    ~Child()
    {
        if (logRead && ready && logLines == 0) silent << QStringLiteral("%1 lines, the last: %2").arg(lines.size()).arg(lines.value(lines.size() - 1).left(200));
    }
    void start(const QString &exe, const QStringList &args, const QProcessEnvironment &envIn, bool merged = false)
    {
        // [crashwin-618] Qt on Windows sends the log of a program without a console window to the debugger, not to stderr,
        // unless this is set. Set here, for the child: wine gives no QT_ variable of the Linux side to a program
        QProcessEnvironment env = envIn;
        env.insert(QStringLiteral("QT_FORCE_STDERR_LOGGING"), QStringLiteral("1"));
        logRead = merged;
        p.setProcessEnvironment(env);
        p.setProcessChannelMode(merged ? QProcess::MergedChannels : QProcess::ForwardedErrorChannel);   // [crashrev-618]
        QObject::connect(&p, &QProcess::readyReadStandardOutput, &p, [this] {
            buf += QString::fromUtf8(p.readAllStandardOutput());
            int nl;
            while ((nl = int(buf.indexOf(QLatin1Char('\n')))) >= 0) {
                const QString l = buf.left(nl).trimmed();
                buf.remove(0, nl + 1);
                if (l.startsWith(QLatin1String("mx."))) ++logLines;   // [crashwin-618] a line of its log ("mx.engine: ...")
                if (l == QLatin1String("READY")) ready = true;
                else if (l.startsWith(QLatin1String("DONE "))) { done = true; doneLine = l; }
                else if (l.startsWith(QLatin1String("ERROR "))) errorLine = l;
                else if (l.startsWith(QLatin1String("CUT "))) cut = true;
                else if (l.startsWith(QLatin1String("STATUS "))) statusLine = l;   // [crashlie-618]
                else if (l.startsWith(QLatin1String("BUSY "))) busyLine = l;   // [crashlie-618] r2m
                else if (l.startsWith(QLatin1String("LATE "))) lateLine = l;
                else if (l.startsWith(QLatin1String("NAMED "))) namedLine = l;
                else if (l.startsWith(QLatin1String("GAP "))) gapLine = l;
                else if (l.startsWith(QLatin1String("TOGGLED "))) toggledLine = l;
                else if (l.startsWith(QLatin1String("INCHECK"))) inCheck = true;
                else if (l.startsWith(QLatin1String("P "))) { lastProgress = l; continue; }
                lines << l;
            }
        });
        p.start(exe, args);
    }
};

// [crashlie-618] r2: the SHA-1 of a file (empty if it cannot be read)
QByteArray sha1OfPath(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return QByteArray();
    QCryptographicHash h(QCryptographicHash::Sha1);
    h.addData(&f);
    return h.result();
}

int envInt(const char *name, int def)
{
    bool ok = false;
    const int v = qEnvironmentVariableIntValue(name, &ok);
    return ok && v > 0 ? v : def;
}
} // namespace

class TstEngineCrash : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void cleanupTestCase();
    void quit_data() { stores(); }
    void quit() { run(QStringLiteral("quit"), 6); }
    void slowquit_data() { stores(); }
    void slowquit() { run(QStringLiteral("slowquit"), 4); }
    void closenow_data() { stores(); }
    void closenow() { run(QStringLiteral("closenow"), 4); }
    void term_data() { stores(); }
    void term() { run(QStringLiteral("term"), 6); }
    void kill_data() { stores(); }
    void kill() { run(QStringLiteral("kill"), 50); }
    void cut_data() { stores(); }
    void cut() { run(QStringLiteral("cut"), 15); }
    void lie_data() { stores(); }
    void lie() { run(QStringLiteral("lie"), 12); }
    // [crashlie-618] the lying disk's power cut right at the end of the download: when the row first shows all its bytes
    // (liedone) and when it says Complete (liecomplete); the next start must check what the cut session wrote
    void liedone_data() { stores(); }
    void liedone() { run(QStringLiteral("liedone"), 1); }
    void liecomplete_data() { stores(); }
    void liecomplete() { run(QStringLiteral("liecomplete"), 1); }
    // [crashlie-618] the same cut, and the BitTorrent record (<ih>.json) zeroed by it (a record rewritten in place and
    // unsynced in the cut run): in the middle of the download (lierecord) and when the row says Complete
    // (lierecordcomplete); torrent stores only
    void lierecord_data() { stores(); }
    void lierecord() { run(QStringLiteral("lierecord"), 1); }
    void lierecordcomplete_data() { stores(); }
    void lierecordcomplete() { run(QStringLiteral("lierecordcomplete"), 1); }
    // [crashlie-618] the price on an honest disk: a power cut when the row says Complete; the next start checks the file
    // once, finds it intact and says Complete again (a torrent seeds again) without fetching anything
    // [crashlie-618] liecomplete, and the incoming folder away at the next start: the torrent is held ("Waiting for its
    // folder"), its check waits for the folder (not ended, nothing judged or fetched), and runs when the folder is back
    void lieaway_data() { stores(); }
    void lieaway() { run(QStringLiteral("lieaway"), 1); }
    void honestcomplete_data() { stores(); }
    void honestcomplete() { run(QStringLiteral("honestcomplete"), 1); }
    // [crashrev-618] review: liecomplete, and the running mark as a cut can leave it although the record says Complete:
    // without the note (the note's write queued behind another sync, or dropped by Close now) (lienote), or empty (a cut
    // between the truncation of a rewrite and its data) (liemarkempty): the zero file is called Complete (expected failure)
    void lienote_data() { stores(); }
    void lienote() { run(QStringLiteral("lienote"), 1); }
    void liemarkempty_data() { stores(); }
    void liemarkempty() { run(QStringLiteral("liemarkempty"), 1); }
    // [crashrev-618] review: honestcomplete, and the user deletes the finished file before the next (unclean) start: the
    // check must not fetch it again by itself, and must end (not wait to be checked for ever, asking every second)
    void liegone_data() { stores(); }
    void liegone() { run(QStringLiteral("liegone"), 1); }
    // [crashlie-618] r2: honestcomplete, and the user edits the finished file in place (same size, a later time) before the
    // next (unclean) start: it was changed after it finished, the check writes nothing over it and fetches nothing
    void lieedit_data() { stores(); }
    void lieedit() { run(QStringLiteral("lieedit"), 1); }
    // [crashlie-618] r2: honestcomplete, then three starts that end with a kill after DONE: the file is read once (its name
    // leaves the running mark when its check ended)
    void liethrice_data() { stores(); }
    void liethrice() { run(QStringLiteral("liethrice"), 1); }
    // [crashlie-618] r2: liecomplete, and "Clear completed" right after the next start: the row that waits for its check is
    // not complete yet (it stays, is checked and repaired)
    void lieclear_data() { stores(); }
    void lieclear() { run(QStringLiteral("lieclear"), 1); }
    // [crashlie-618] r2: liecomplete, and the next start ends in its own write of the running mark (between the open and
    // the data): the mark still names the download (a new file renamed over it), the start after checks and repairs it
    void liemarkcut_data() { stores(); }
    void liemarkcut() { run(QStringLiteral("liemarkcut"), 1); }
    // [crashrev2-618] review, [crashlie-618] r2m: liecomplete (the file zeros), and its time reads 30 s later than the
    // completion without anybody changing it (a file server's clock ahead, a FAT drive after the change of summer time):
    // the check reads it, finds the damage and calls it changed: nothing repaired or fetched, and it is not offered (the
    // engine keeps it from the library, its torrent paused), also 10 s later
    void lieskew_data() { stores(); }
    void lieskew() { run(QStringLiteral("lieskew"), 1); }
    // [crashlie-618] r2m: honestcomplete, and the time of the intact file reads 30 s later: read, intact, shared again
    // [crashlie-618] r2n: lieskew, then a start after a proper quit, and the user's Pause and Resume of its seeding: nothing
    // fetched, the file unchanged, still not offered (torrent only: a part file has no seeding to resume)
    void lieskewrestart_data() { stores(); }
    void lieskewrestart() { run(QStringLiteral("lieskewrestart"), 1); }
    // [btaway-618] round 8c: the same with its resume data gone before the row's start (a full check, nothing on trust):
    // held, nothing fetched, the file unchanged
    void lieskewrestartnoresume_data() { stores(); }
    void lieskewrestartnoresume() { run(QStringLiteral("lieskewrestartnoresume"), 1); }
    void lieeditrun_data() { stores(); }
    void lieeditrun() { run(QStringLiteral("lieeditrun"), 1); }
    void lieeditredo_data() { stores(); }
    void lieeditredo() { run(QStringLiteral("lieeditredo"), 1); }
    void lieskewok_data() { stores(); }
    void lieskewok() { run(QStringLiteral("lieskewok"), 1); }
    // [crashlie-618] r2m: liecomplete, then a start that is quit properly while the row is checked: the start after it
    // checks it (the end's mark names it) and repairs it
    void liequitcheck_data() { stores(); }
    void liequitcheck() { run(QStringLiteral("liequitcheck"), 1); }
    // [crashlie-618] r2m: liecomplete, and each sync of the running mark takes 20 s (the note waits behind the start's): the
    // row says Complete only after the 5 s bound (the note is not on the disk), its record says so; the cut, then a mark
    // whose time turns the net of "completed after the mark" off: the start checks it for its record's word, and repairs it
    void lieslownote_data() { stores(); }
    void lieslownote() { run(QStringLiteral("lieslownote"), 1); }
    void movekill();
    void listkill_data();
    void listkill();
    void throughput();

private:
    void stores()
    {
        QTest::addColumn<QString>("store");
        for (const char *s : {"ed2k", "tth", "whole", "torrent", "merged"}) QTest::newRow(s) << QString::fromLatin1(s);
    }
    void run(const QString &method, int defRounds);
    Outcome scenario(const QString &store, const QString &method, int rounds, qint64 size, int rate, const QString &name);
    bool seed(qint64 size);

    std::unique_ptr<BtNode> m_seeder;
    QString m_root, m_torrentFile;
    qint64 m_seedSize = 0;
    quint32 m_seed = 4711;
    QRandomGenerator m_rng{20261124};
};

void TstEngineCrash::initTestCase()
{
    m_root = testRoot() + QStringLiteral("/crash-%1").arg(QCoreApplication::applicationPid());   // ctest runs several at once
    QDir(m_root).removeRecursively();
    QDir().mkpath(m_root);
    QVERIFY(QFileInfo::exists(QCoreApplication::applicationDirPath() + QStringLiteral("/crash_child")) ||
            QFileInfo::exists(QCoreApplication::applicationDirPath() + QStringLiteral("/crash_child.exe")));
}

void TstEngineCrash::cleanupTestCase()
{
    m_seeder.reset();
    QDir(m_root).removeRecursively();
}

bool TstEngineCrash::seed(qint64 size)
{
    if (m_seeder && m_seedSize == size) return true;
    m_seeder.reset();
    const QString src = m_root + QStringLiteral("/seed/payload.bin");
    QDir().mkpath(QFileInfo(src).absolutePath());
    {
        QFile f(src);
        if (!f.open(QIODevice::WriteOnly)) return false;
        f.write(randomBytes(size, m_seed));
    }
    m_seeder = std::make_unique<BtNode>(m_root + QStringLiteral("/seeder"));
    if (!m_seeder->start()) return false;
    QSignalSpy ready(m_seeder->ev, &BitTorrentEvents::seedReady);
    QString err;
    if (!m_seeder->be->seedLocalFile(src, &err)) return false;
    if (!QTest::qWaitFor([&] { return !ready.isEmpty(); }, 120000)) return false;
    const QString tid = ready.first().at(1).toString();
    m_torrentFile = m_root + QStringLiteral("/seeder/bt/torrents/") + tid + QStringLiteral(".torrent");
    m_seedSize = size;
    return QTest::qWaitFor([&] { return QFileInfo(m_torrentFile).size() > 0; }, 10000);
}

void TstEngineCrash::run(const QString &method, int defRounds)
{
    QFETCH(QString, store);
    if (method.startsWith(QLatin1String("lierecord")) && store != QLatin1String("torrent") && store != QLatin1String("merged"))
        QSKIP("[crashlie-618] a part-file download has no BitTorrent record");
    if (method == QLatin1String("lieaway") && store != QLatin1String("torrent"))
        QSKIP("[crashlie-618] the row for a held torrent");
    const bool review = method == QLatin1String("lienote") || method == QLatin1String("liemarkempty") || method == QLatin1String("liegone")
                        || method == QLatin1String("lieedit") || method == QLatin1String("lieeditredo") || method == QLatin1String("lieeditrun") || method == QLatin1String("liethrice") || method == QLatin1String("lieclear")
                        || method == QLatin1String("liemarkcut") || method == QLatin1String("lieskew") || method == QLatin1String("lieskewok")
                        || method == QLatin1String("liequitcheck") || method == QLatin1String("lieslownote") || method.startsWith(QLatin1String("lieskewrestart"));
    if (review && store != QLatin1String("torrent") && store != QLatin1String("ed2k")) QSKIP("[crashrev-618] torrent and ed2k only");
    if (method == QLatin1String("lieslownote") && store != QLatin1String("ed2k")) QSKIP("[crashlie-618] r2m ed2k only (one completion path)");
    if (method.startsWith(QLatin1String("lieskewrestart")) && store != QLatin1String("torrent")) QSKIP("[crashlie-618] r2n torrent only");
    const int rounds = envInt("MX_CRASH_ROUNDS", defRounds);
    const qint64 size = qint64(envInt("MX_CRASH_SIZE_MB", 40)) << 20;
    // the download must outlast the rounds: about 1.2 s of downloading per round
    const int rate = int(qBound<qint64>(qint64(256 * 1024), size / (qint64(rounds) * 6 / 5 + 4), qint64(64 << 20)));
    Child::silent.clear();
    const Outcome o = scenario(store, method, rounds, size, rate, method + QLatin1Char('-') + store);
    // [crashwin-618] red also when every other check of the row holds: without the child's log they prove less than they say
    QVERIFY2(Child::silent.isEmpty(), qPrintable(QStringLiteral("a child whose log is read gave no line of it: ") + Child::silent.join(QLatin1String("; "))));
    const QByteArray want = QCryptographicHash::hash(randomBytes(size, m_seed), QCryptographicHash::Sha1);
    if (method == QLatin1String("liegone")) {   // [crashrev-618]
        qInfo("RESULT liegone %s: file back %d, check lines %d, last %s; %s", qPrintable(store), int(o.goneBack), o.checkLines,
              qPrintable(o.goneProgress), qPrintable(o.error));
        QVERIFY2(o.error.isEmpty(), qPrintable(o.error + QLatin1Char(' ') + o.log.right(1500)));
        // the owner's rule: a finished file the user deleted is not downloaded again by itself
        QVERIFY2(!o.goneBack, qPrintable(QStringLiteral("the deleted file was fetched again by itself: ") + o.goneProgress));
        // the check ends: the row does not wait to be checked for ever, asking again every second
        QVERIFY2(!o.goneProgress.contains(QLatin1String("Waiting to be checked")) && o.checkLines <= 2,
                 qPrintable(QStringLiteral("%1 checks begun; %2").arg(o.checkLines).arg(o.goneProgress)));
        return;
    }
    // [crashlie-618] r2m: the LATE line's fields: state, torrent paused, sharing, busy, status
    const QString lateBusy = o.late.section(QLatin1Char(' '), 4, 4), latePaused = o.late.section(QLatin1Char(' '), 2, 2);
    const bool isTorrent = store == QLatin1String("torrent");
    if (method == QLatin1String("lieeditrun")) {   // [btaway-618] round 8d: kept as changed, then the backend asked to run it
        qInfo("RESULT lieeditrun %s: file kept %d, status %s, late %s; %s", qPrintable(store), int(o.editKept), qPrintable(o.status), qPrintable(o.late),
              qPrintable(o.error));
        QVERIFY2(o.error.isEmpty() && o.done, qPrintable(o.error + QLatin1Char(' ') + o.log.right(1500)));
        QVERIFY2(o.status.contains(QLatin1String("changed")), qPrintable(o.status));
        // the check after the unclean stop ended in keepChanged (its pause spends the check that may repair): the run asked
        // for afterwards writes nothing into the changed file
        QVERIFY2(o.editKept, qPrintable(QStringLiteral("the changed file was written into: ") + o.log.right(1500)));
        QVERIFY2(!o.log.contains(QLatin1String("downloading again")), qPrintable(o.log.right(1500)));
        return;
    }
    if (method == QLatin1String("lieeditredo")) {   // [btaway-618] round 8c: Restart Download on a row kept as changed
        qInfo("RESULT lieeditredo %s: file kept %d, %s, %s, status %s; %s", qPrintable(store), int(o.editKept), qPrintable(o.restart), qPrintable(o.redone),
              qPrintable(o.status), qPrintable(o.error));
        QVERIFY2(o.error.isEmpty() && o.done, qPrintable(o.error + QLatin1Char(' ') + o.log.right(1500)));
        QVERIFY2(o.status.contains(QLatin1String("changed")), qPrintable(o.status));
        QVERIFY2(o.editKept, qPrintable(QStringLiteral("the changed file was written over or deleted: ") + o.restart + QLatin1Char(' ') + o.redone));
        // refused, a torrent and a part file alike (a torrent: the delete rules keep the changed file and the new torrent
        // writes into it; a part file: the new download's file took its place at its name)
        QVERIFY2(o.restart.startsWith(QLatin1String("RESTART 0 ")) && o.restart.contains(QLatin1String("Restart Download would write into it")), qPrintable(o.restart));
        QVERIFY2(o.status.contains(QLatin1String("Verify File repairs it")), qPrintable(o.status));
        return;
    }
    if (method == QLatin1String("lieedit") || method == QLatin1String("lieskew") || method.startsWith(QLatin1String("lieskewrestart"))) {   // [crashlie-618] r2, r2m: changed after it finished
        qInfo("RESULT %s %s: file kept %d, check lines %d, status %s, %s, %s, late %s; %s", qPrintable(method), qPrintable(store), int(o.editKept),
              o.checkLines, qPrintable(o.status), qPrintable(o.busy), qPrintable(o.named), qPrintable(o.late), qPrintable(o.error));
        QVERIFY2(o.error.isEmpty() && o.done, qPrintable(o.error + QLatin1Char(' ') + o.log.right(1500)));
        QVERIFY2(o.editKept, qPrintable(QStringLiteral("the file was written over: ") + o.log.right(1500)));
        QVERIFY2(o.checkLines == 1, qPrintable(QStringLiteral("the file was not read (the time replaced the read): ") + o.log.right(1500)));
        QVERIFY2(o.status.contains(QLatin1String("changed")) && !o.status.contains(QLatin1String("Waiting to be checked")), qPrintable(o.status));
        QVERIFY2(!o.log.contains(QLatin1String("downloading again")), qPrintable(o.log.right(1500)));
        // not offered: the engine keeps the file from the library, at once and 10 s later; its torrent stays paused
        QVERIFY2(o.busy == QLatin1String("BUSY 1") && lateBusy == QLatin1String("1"), qPrintable(o.busy + QLatin1String(" / ") + o.late));
        if (isTorrent) QVERIFY2(latePaused == QLatin1String("1"), qPrintable(o.late));
        // not the file the read proved any more: no hash of it may be named to another party, nothing proved is kept
        QVERIFY2(o.named == QLatin1String("NAMED 0 0"), qPrintable(o.named));
        // r2n: after the restart neither Pause nor Resume of its seeding is offered (and the two pressed changed nothing)
        if (method.startsWith(QLatin1String("lieskewrestart"))) QVERIFY2(o.toggled == QLatin1String("TOGGLED -1"), qPrintable(o.toggled + QLatin1Char(' ') + o.log.right(800)));
        return;
    }
    if (method == QLatin1String("lieskewok")) {   // [crashlie-618] r2m: read, intact, shared again
        qInfo("RESULT lieskewok %s: right %d, status %s, %s, %s, late %s; %s", qPrintable(store), int(o.sha1 == want), qPrintable(o.status),
              qPrintable(o.busy), qPrintable(o.named), qPrintable(o.late), qPrintable(o.error));
        QVERIFY2(o.error.isEmpty() && o.done && o.sha1 == want, qPrintable(o.error + QLatin1Char(' ') + o.log.right(1500)));
        QVERIFY2(o.checkLines == 1 && o.status.contains(QLatin1String("verified intact")), qPrintable(o.status + QLatin1Char(' ') + o.log.right(1500)));
        QVERIFY2(o.busy == QLatin1String("BUSY 0") && lateBusy == QLatin1String("0"), qPrintable(o.busy + QLatin1String(" / ") + o.late));
        if (isTorrent) QVERIFY2(latePaused == QLatin1String("0"), qPrintable(QStringLiteral("not seeding again: ") + o.late));
        // read and intact: named again under what is the user's own and what its read proved
        QVERIFY2(o.named.startsWith(QLatin1String("NAMED ")) && o.named != QLatin1String("NAMED 0 0") && !o.named.startsWith(QLatin1String("NAMED 0 ")),
                 qPrintable(o.named));
        return;
    }
    if (method == QLatin1String("liethrice")) {   // [crashlie-618] r2: one check in three unclean starts
        qInfo("RESULT liethrice %s: checks begun %d; %s", qPrintable(store), o.checkLines, qPrintable(o.error));
        QVERIFY2(o.error.isEmpty() && o.done, qPrintable(o.error + QLatin1Char(' ') + o.log.right(1500)));
        QVERIFY2(o.sha1 == want, qPrintable(o.log.right(1500)));
        QCOMPARE(o.checkLines, 1);
        return;
    }
    if (method == QLatin1String("liequitcheck"))   // [crashlie-618] r2m
        QVERIFY2(o.inCheck, qPrintable(QStringLiteral("the start was not quit during the check: ") + o.log.right(1500)));
    if (method == QLatin1String("lieslownote")) {   // [crashlie-618] r2m: not Complete before the bound (the note was not synced)
        qInfo("lieslownote: all bytes in .. Complete %d ms", o.gapMs);
        QVERIFY2(o.gapMs >= 5000, qPrintable(QStringLiteral("Complete %1 ms after all bytes were in: ").arg(o.gapMs) + o.log.right(1500)));
    }
    const bool good = o.done && o.sha1 == want;
    qInfo("RESULT %s %s: %d stops before it finished, %s%s", qPrintable(method), qPrintable(store), o.rounds,
          good ? "the finished file has the right hash" : o.done ? "the finished file is CORRUPT" : "not finished: ",
          qPrintable(o.error));
    QVERIFY2(o.done, qPrintable(o.error + QLatin1Char(' ') + o.log.right(1500)));
    QVERIFY2(good, qPrintable(QStringLiteral("sha1 %1, expected %2; %3").arg(QString::fromLatin1(o.sha1.toHex()), QString::fromLatin1(want.toHex()), o.log.right(1500))));
    if (method == QLatin1String("honestcomplete")) {   // [crashlie-618] checked once, found intact, nothing fetched again
        const QString st = o.status.mid(7);   // "<state> <torrent paused> <sharing> <status>"
        qInfo("honest disk, the last start: %s", qPrintable(st));
        QVERIFY2(st.contains(QLatin1String("verified intact")), qPrintable(st));
        if (store == QLatin1String("torrent") || store == QLatin1String("merged"))   // seeded again: running in the backend
            QVERIFY2(st.section(QLatin1Char(' '), 1, 1) == QLatin1String("0"), qPrintable(QStringLiteral("not seeding again: ") + st));
    }
}

Outcome TstEngineCrash::scenario(const QString &store, const QString &method, int rounds, qint64 size, int rate, const QString &name)
{
    Outcome o;
    const bool torrent = store == QLatin1String("torrent") || store == QLatin1String("merged");
    if (torrent && !seed(size)) {
        o.error = QStringLiteral("the local seed did not start");
        return o;
    }
    const QString root = m_root + QLatin1Char('/') + name;
    QDir(root).removeRecursively();
    QDir().mkpath(root);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    int fastRate = rate;
    if (method == QLatin1String("slowquit") || method == QLatin1String("closenow")) {
        env.insert(QStringLiteral("MX_TEST_SLOW_WRITE_MS"), QStringLiteral("25"));
        fastRate = rate * 4;   // the source is faster than the disk: writes pile up
    }
    // [crashlie-618] one cut on the lying disk: at the end of the download (liedone, liecomplete, lierecordcomplete) or in
    // its middle (lierecord); lierecord* zero the BitTorrent record with it
    const bool zeroRecord = method.startsWith(QLatin1String("lierecord"));
    const bool honest = method == QLatin1String("honestcomplete");   // the cut at Complete on a disk that keeps its syncs
    const bool away = method == QLatin1String("lieaway");
    // [crashrev-618] review rows: the mark without the note / empty (lying disk), the finished file deleted (honest disk)
    const bool lostNote = method == QLatin1String("lienote"), emptyMark = method == QLatin1String("liemarkempty");
    const bool goneFile = method == QLatin1String("liegone");
    // [crashlie-618] r2: the file edited after it finished, three unclean starts (honest disk), Clear completed (lying disk)
    const bool redo = method == QLatin1String("lieeditredo");   // [btaway-618] round 8c
    const bool runAtDone = method == QLatin1String("lieeditrun");   // [btaway-618] round 8d
    const bool editFile = method == QLatin1String("lieedit") || redo || runAtDone, thrice = method == QLatin1String("liethrice");
    const bool clearAtStart = method == QLatin1String("lieclear"), markCut = method == QLatin1String("liemarkcut");
    // [crashlie-618] r2m: the time later than the completion (zeros / intact), a quit during the check, a slow mark
    const bool skewRestart = method.startsWith(QLatin1String("lieskewrestart"));   // [crashlie-618] r2n
    const bool skew = method == QLatin1String("lieskew") || skewRestart, skewOk = method == QLatin1String("lieskewok");
    const bool quitCheck = method == QLatin1String("liequitcheck"), slowNote = method == QLatin1String("lieslownote");
    const bool atEnd = method == QLatin1String("liedone") || method == QLatin1String("liecomplete") || method == QLatin1String("lierecordcomplete") || honest
                       || away || lostNote || emptyMark || goneFile || editFile || thrice || clearAtStart || markCut || skew || skewOk || quitCheck
                       || slowNote;
    const bool oneCut = atEnd || zeroRecord;
    if (method == QLatin1String("cut") || method == QLatin1String("lie") || oneCut) env.insert(QStringLiteral("MX_TEST_POWERCUT"), QStringLiteral("1"));
    if (method == QLatin1String("lie") || (oneCut && !honest && !goneFile && !editFile && !thrice && !skewOk))
        env.insert(QStringLiteral("MX_TEST_POWERCUT_LIE"), QStringLiteral("1"));
    if (clearAtStart) env.insert(QStringLiteral("MX_CRASH_CLEAR_AT_START"), QStringLiteral("1"));
    if (zeroRecord) env.insert(QStringLiteral("MX_CRASH_ZERO_BTRECORD"), QStringLiteral("1"));
    // [crashlie-618] r2m: the cut run only: each sync of the running mark takes 20 s (the start's first: the note waits behind it)
    if (slowNote) env.insert(QStringLiteral("MX_TEST_MARK_SLOW_SYNC_MS"), QStringLiteral("20000"));
    const QString exe = QCoreApplication::applicationDirPath() + QStringLiteral("/crash_child");
    QStringList base = {QStringLiteral("--root"), root, QStringLiteral("--store"), store, QStringLiteral("--size"), QString::number(size),
                        QStringLiteral("--seed"), QString::number(m_seed), QStringLiteral("--rate"), QString::number(fastRate)};
    if (torrent) base << QStringLiteral("--peer") << m_seeder->endpoint() << QStringLiteral("--torrent") << m_torrentFile;
    QStringList log;
    for (int round = 1; round <= rounds && !o.done; ++round) {
        const int alive = 300 + int(m_rng.bounded(1900));
        QStringList args = base;
        if (method == QLatin1String("quit") || method == QLatin1String("slowquit"))
            args << QStringLiteral("--stop") << QStringLiteral("quit") << QStringLiteral("--after") << QString::number(alive);
        else if (method == QLatin1String("closenow"))
            args << QStringLiteral("--stop") << QStringLiteral("closenow") << QStringLiteral("--after") << QString::number(alive);
        else if (method == QLatin1String("lie"))   // a power cut every run, on a disk that lies about its syncs
            args << QStringLiteral("--stop") << QStringLiteral("cut") << QStringLiteral("--after") << QString::number(alive);
        else if (method == QLatin1String("cut"))   // a quit, then a power cut in the next run, and so on
            args << QStringLiteral("--stop") << (round % 2 ? QStringLiteral("quit") : QStringLiteral("cut")) << QStringLiteral("--after")
                 << QString::number(alive);
        else if (atEnd)   // [crashlie-618] the cut at the end: right when all bytes are in, or when the row says Complete
            args << QStringLiteral("--stop") << (method == QLatin1String("liedone") ? QStringLiteral("cutdone") : QStringLiteral("cutcomplete"))
                 << QStringLiteral("--after") << QStringLiteral("0");
        else if (zeroRecord)   // [crashlie-618] lierecord: when the row shows half of the file (its resume data claims pieces)
            args << QStringLiteral("--stop") << QStringLiteral("cuthalf") << QStringLiteral("--after") << QStringLiteral("0");
        Child c;
        c.start(exe, args, env);
        if (!c.p.waitForStarted(10000)) { o.error = QStringLiteral("crash_child did not start"); return o; }
        (void)QTest::qWaitFor([&] { return c.ready || c.p.state() == QProcess::NotRunning; }, 30000);
        if (method == QLatin1String("kill") || method == QLatin1String("term")) {
            (void)QTest::qWaitFor([&] { return c.done || c.p.state() == QProcess::NotRunning; }, alive);
            if (c.p.state() != QProcess::NotRunning) {
#ifdef Q_OS_WIN
                c.p.kill();   // Windows has no SIGTERM for a console program: TerminateProcess, this child only
#else
                if (method == QLatin1String("kill")) c.p.kill();   // SIGKILL, this child only
                else c.p.terminate();                              // SIGTERM
#endif
            }
        }
        if (!c.p.waitForFinished(method == QLatin1String("slowquit") ? 120000 : 60000)) {
            c.p.kill();
            c.p.waitForFinished(5000);
            log << QStringLiteral("round %1: did not end, killed").arg(round);
        }
        QCoreApplication::processEvents();
        log << QStringLiteral("round %1 (%2 ms): exit %3 %4; %5 %6").arg(round).arg(alive).arg(c.p.exitCode())
                   .arg(c.p.exitStatus() == QProcess::CrashExit ? QStringLiteral("killed") : QStringLiteral("ended"), c.lastProgress,
                        c.lines.join(QLatin1String(" | ")).right(300));
        qInfo("%s", qPrintable(log.last().left(400)));
        if (!c.errorLine.isEmpty()) { o.error = c.errorLine; o.log = log.join(QLatin1Char('\n')); return o; }
        if (oneCut && !c.cut) {   // [crashlie-618] the row proves nothing without its cut
            o.error = QStringLiteral("round %1 ended without its cut").arg(round);
            o.log = log.join(QLatin1Char('\n'));
            return o;
        }
        if (c.done) { o.done = true; o.doneLine = c.doneLine; break; }
        if (!c.gapLine.isEmpty()) o.gapMs = c.gapLine.mid(4).toInt();   // [crashlie-618] r2m
        o.rounds = round;
    }
    env.remove(QStringLiteral("MX_TEST_MARK_SLOW_SYNC_MS"));   // [crashlie-618] r2m
    // [crashlie-618] MX_CRASH_KEEP_CUT=<dir>: the profile as the last cut left it is copied there (to read its records)
    if (const QString keep = qEnvironmentVariable("MX_CRASH_KEEP_CUT"); !keep.isEmpty() && !o.done) {
        QDir(keep).removeRecursively();
        QProcess::execute(QStringLiteral("cp"), {QStringLiteral("-a"), root, keep});
    }
    if (!o.done) {   // the last start: let it finish
        const QString incoming = root + QStringLiteral("/incoming"), gone = root + QStringLiteral("/incoming-away");
        if (away && !QDir().rename(incoming, gone)) { o.error = QStringLiteral("cannot take the incoming folder away"); return o; }
        if (lostNote || emptyMark) {   // [crashrev-618] the mark as the cut could leave it
            QFile m(root + QStringLiteral("/octomx.running"));
            if (!m.open(QIODevice::ReadOnly)) { o.error = QStringLiteral("no running mark after the cut"); return o; }
            const QList<QByteArray> lines = m.readAll().split('\n');
            m.close();
            // [crashlie-618] r2: the mark as the cut left it keeps the time of its last write (the rewrite below is the test's)
            const QDateTime markTime = QFileInfo(m.fileName()).lastModified();
            QByteArray keep;
            int named = 0;
            for (const QByteArray &l : lines) {
                if (l.startsWith("complete in this session: ")) ++named;
                else if (!l.isEmpty()) keep += l + '\n';
            }
            log << QStringLiteral("mark after the cut: %1 named; rewritten %2").arg(named).arg(lostNote ? QStringLiteral("without them") : QStringLiteral("empty"));
            qInfo("%s", qPrintable(log.last()));
            if (named == 0) { o.error = QStringLiteral("the cut's mark names nothing: the row proves nothing"); return o; }
            if (!m.open(QIODevice::WriteOnly | QIODevice::Truncate)) { o.error = QStringLiteral("cannot rewrite the mark"); return o; }
            if (lostNote) m.write(keep);
            m.flush();
            // [crashlie-618] r2: with the order fixed a cut of ours cannot leave "Complete, not named" behind a mark written
            // after the note was queued (every write has every name noted before it); the state that can be: a note that
            // never got to the disk (its completion waited 5 s for it, then went on), the mark's last write older than the
            // completion. The empty mark keeps the time of the cut's
            m.setFileTime(lostNote ? QDateTime::currentDateTime().addSecs(-30) : markTime, QFileDevice::FileModificationTime);
            m.close();
        }
        if (goneFile) {   // [crashrev-618] the user deleted the finished file (after its completion, before this start)
            const QString payload = root + QStringLiteral("/incoming/payload.bin");
            if (!QFile::exists(payload) || !QFile::remove(payload)) { o.error = QStringLiteral("no finished file to delete at ") + payload; return o; }
            Child c;
            c.start(exe, base, env, true);
            c.p.waitForStarted(10000);
            (void)QTest::qWaitFor([&] { return c.done || !c.errorLine.isEmpty() || c.p.state() == QProcess::NotRunning; }, 20000);
            o.goneBack = QFile::exists(payload);
            o.goneProgress = c.lastProgress;
            for (const QString &l : std::as_const(c.lines))
                if (l.contains(QLatin1String("check after an unclean stop: verifying"))) ++o.checkLines;
            if (!c.errorLine.isEmpty()) o.error = c.errorLine;
            if (c.p.state() != QProcess::NotRunning) c.p.kill();   // this child only
            c.p.waitForFinished(5000);
            QStringList notable;
            for (const QString &l : std::as_const(c.lines))
                if (l.contains(QLatin1String("unclean stop")) || l.contains(QLatin1String("Verify File")) || l.contains(QLatin1String("DONE")))
                    notable << l.left(220);
            log << QStringLiteral("gone start: %1 | %2").arg(o.goneProgress, notable.mid(0, 6).join(QLatin1String(" | ")));
            qInfo("%s", qPrintable(log.last().left(1500)));
            o.log = log.join(QLatin1Char('\n'));
            return o;
        }
        if (editFile || skew || skewOk) {
            // [crashlie-618] r2: the user edits the finished file in place (tags: same size), after it finished; r2m: or nobody
            // does and its time reads 30 s later (zeros: lieskew, intact: lieskewok). Then a start, killed 10 s after DONE
            const QString payload = root + QStringLiteral("/incoming/payload.bin");
            QFile f(payload);
            if (!f.open(QIODevice::ReadWrite) || (editFile && (!f.seek(0) || f.write("OctoMX test: the user's own tags") != 32))) {
                o.error = QStringLiteral("cannot edit the finished file at ") + payload;
                return o;
            }
            f.flush();
            if (!f.setFileTime(QDateTime::currentDateTime().addSecs(30), QFileDevice::FileModificationTime)) {   // later than its completion
                o.error = QStringLiteral("cannot set the time of the finished file");
                return o;
            }
            f.close();
            const QByteArray before = sha1OfPath(payload);
            QProcessEnvironment lateEnv = env;
            if (redo) lateEnv.insert(QStringLiteral("MX_CRASH_RESTART_AT_DONE"), QStringLiteral("1"));
            else lateEnv.insert(QStringLiteral("MX_CRASH_KILL_AFTER_DONE_MS"), QStringLiteral("10000"));
            if (runAtDone) lateEnv.insert(QStringLiteral("MX_CRASH_RUN_AT_DONE"), QStringLiteral("1"));
            if (skewRestart) {   // [crashlie-618] r2n: the start that checks it ends with the proper quit at DONE; the next one is the row's
                Child first;
                first.start(exe, base, env, true);
                first.p.waitForStarted(10000);
                (void)QTest::qWaitFor([&] { return first.p.state() == QProcess::NotRunning; }, 240000);
                if (first.p.state() != QProcess::NotRunning) first.p.kill();   // this child only
                first.p.waitForFinished(5000);
                for (const QString &l : std::as_const(first.lines))
                    if (l.contains(QLatin1String("check after an unclean stop: verifying"))) ++o.checkLines;
                log << QStringLiteral("checking start (quit at DONE): %1 | %2").arg(first.statusLine, first.busyLine);
                qInfo("%s", qPrintable(log.last()));
                if (!first.done || !first.statusLine.contains(QLatin1String("changed"))) {
                    o.error = QStringLiteral("the checking start did not end as changed: ") + first.statusLine + first.errorLine;
                    o.log = log.join(QLatin1Char('\n'));
                    return o;
                }
                lateEnv.insert(QStringLiteral("MX_CRASH_SEED_TOGGLE"), QStringLiteral("1"));
                if (method == QLatin1String("lieskewrestartnoresume")) {   // [btaway-618] round 8c: its resume data gone
                    const QFileInfoList rs = QDir(root + QStringLiteral("/nodeB/bt/torrents")).entryInfoList({QStringLiteral("*.fastresume")}, QDir::Files);
                    for (const QFileInfo &r : rs) QFile::remove(r.absoluteFilePath());
                    log << QStringLiteral("resume data removed: %1").arg(rs.size());
                    qInfo("%s", qPrintable(log.last()));
                    if (rs.isEmpty()) {
                        o.error = QStringLiteral("no resume data to remove: the row proves nothing");
                        o.log = log.join(QLatin1Char('\n'));
                        return o;
                    }
                }
            }
            Child c;
            c.start(exe, base, lateEnv, true);
            c.p.waitForStarted(10000);
            (void)QTest::qWaitFor([&] { return c.p.state() == QProcess::NotRunning; }, 240000);
            if (c.p.state() != QProcess::NotRunning) c.p.kill();   // this child only
            c.p.waitForFinished(5000);
            o.goneProgress = c.lastProgress;
            o.toggled = c.toggledLine;   // r2n
            for (const QString &l : std::as_const(c.lines)) {   // [btaway-618] round 8c
                if (l.startsWith(QLatin1String("RESTART "))) o.restart = l;
                if (l.startsWith(QLatin1String("REDONE "))) o.redone = l;
            }
            for (const QString &l : std::as_const(c.lines))
                if (l.contains(QLatin1String("check after an unclean stop: verifying"))) ++o.checkLines;
            if (!c.errorLine.isEmpty()) o.error = c.errorLine;
            o.done = c.done;
            o.doneLine = c.doneLine;
            o.status = c.statusLine;
            o.busy = c.busyLine;
            o.late = c.lateLine;
            o.named = c.namedLine;
            o.editKept = sha1OfPath(payload) == before;
            QStringList notable;
            for (const QString &l : std::as_const(c.lines))
                if (l.contains(QLatin1String("unclean stop")) || l.contains(QLatin1String("Verify File")) || l.contains(QLatin1String("DONE"))
                    || l.contains(QLatin1String("STATUS")) || l.contains(QLatin1String("LATE")) || l.contains(QLatin1String("downloading again")))
                    notable << l.left(220);
            log << QStringLiteral("changed start: %1 | %2").arg(o.goneProgress, notable.mid(0, 12).join(QLatin1String(" | ")));
            qInfo("%s", qPrintable(log.last().left(2000)));
            if (o.done) o.sha1 = QByteArray::fromHex(o.doneLine.split(QLatin1Char(' ')).value(1).toLatin1());
            o.log = log.join(QLatin1Char('\n'));
            return o;
        }
        if (slowNote) {   // [crashlie-618] r2m: the mark as the cut left it (without the note), its time 2 minutes ahead
            QFile m(root + QStringLiteral("/octomx.running"));
            const QByteArray body = m.open(QIODevice::ReadOnly) ? m.readAll() : QByteArray();
            m.close();
            log << QStringLiteral("mark after the cut: %1 bytes, %2").arg(body.size()).arg(body.contains("complete in this session: ") ? QStringLiteral("names the download") : QStringLiteral("names nobody"));
            qInfo("%s", qPrintable(log.last()));
            if (body.isEmpty() || body.contains("complete in this session: ")) {
                o.error = QStringLiteral("the note got to the disk (or no mark): the row proves nothing: ") + log.last();
                o.log = log.join(QLatin1Char('\n'));
                return o;
            }
            if (!m.open(QIODevice::ReadWrite) || !m.setFileTime(QDateTime::currentDateTime().addSecs(120), QFileDevice::FileModificationTime)) {
                o.error = QStringLiteral("cannot set the time of the mark");
                return o;
            }
            m.close();
        }
        if (quitCheck) {   // [crashlie-618] r2m: a start quit properly while the row is checked
            QProcessEnvironment qEnv = env;
            qEnv.insert(QStringLiteral("MX_CRASH_QUIT_IN_CHECK"), QStringLiteral("1"));
            Child c;
            c.start(exe, base, qEnv, true);
            c.p.waitForStarted(10000);
            (void)QTest::qWaitFor([&] { return c.p.state() == QProcess::NotRunning; }, 120000);
            if (c.p.state() != QProcess::NotRunning) c.p.kill();   // this child only
            c.p.waitForFinished(5000);
            o.inCheck = c.inCheck;
            QFile m(root + QStringLiteral("/octomx.running"));
            const QByteArray body = m.open(QIODevice::ReadOnly) ? m.readAll() : QByteArray();
            log << QStringLiteral("start quit in the check (exit %1, %2): %3; the mark: %4").arg(c.p.exitCode()).arg(c.inCheck ? QStringLiteral("in check") : QStringLiteral("NOT in check"))
                       .arg(c.lastProgress, QString::fromUtf8(body.left(200)).replace(QLatin1Char('\n'), QLatin1String(" / ")));
            qInfo("%s", qPrintable(log.last()));
            QStringList notable;
            for (const QString &l : std::as_const(c.lines))
                if (l.contains(QLatin1String("unclean")) || l.contains(QLatin1String("INCHECK")) || l.contains(QLatin1String("QUIT"))
                    || l.contains(QLatin1String("running mark")) || l.contains(QLatin1String("repair")) || l.contains(QLatin1String("checked")))
                    notable << l.left(200);
            qInfo("quit start: %s", qPrintable(notable.join(QLatin1String(" | ")).left(2500)));
            if (c.done) {
                o.error = QStringLiteral("the start meant to be quit in the check finished: ") + c.doneLine;
                o.log = log.join(QLatin1Char('\n'));
                return o;
            }
        }
        const auto countChecks = [](const Child &c) {
            int n = 0;
            for (const QString &l : std::as_const(c.lines))
                if (l.contains(QLatin1String("check after an unclean stop: verifying"))) ++n;
            return n;
        };
        if (markCut) {   // [crashlie-618] r2: a start that ends in its own write of the mark
            QProcessEnvironment cutEnv = env;
            cutEnv.insert(QStringLiteral("MX_TEST_MARK_CUT"), QStringLiteral("1"));
            Child c;
            c.start(exe, base, cutEnv, true);
            c.p.waitForStarted(10000);
            (void)QTest::qWaitFor([&] { return c.p.state() == QProcess::NotRunning; }, 60000);
            if (c.p.state() != QProcess::NotRunning) c.p.kill();   // this child only
            c.p.waitForFinished(5000);
            QFile m(root + QStringLiteral("/octomx.running"));
            const QByteArray body = m.open(QIODevice::ReadOnly) ? m.readAll() : QByteArray();
            log << QStringLiteral("start ended in its write of the mark (exit %1): the mark has %2 bytes, %3").arg(c.p.exitCode()).arg(body.size())
                       .arg(body.contains("complete in this session: ") ? QStringLiteral("names the download") : QStringLiteral("names nobody"));
            qInfo("%s", qPrintable(log.last()));
            if (!body.contains("complete in this session: ")) {
                o.error = QStringLiteral("the mark lost the download's name in a write a cut ended: ") + log.last();
                o.log = log.join(QLatin1Char('\n'));
                return o;
            }
        }
        // [crashlie-618] r2m: the net of "completed after the mark's time" takes 6 s before the mark's time: a start within 6 s
        // of the completion checks it once more (one read, expected); this row is about the name leaving the mark
        if (thrice) QTest::qWait(7000);
        for (int k = 0; thrice && k < 2; ++k) {   // [crashlie-618] r2: two starts that end with a kill after DONE
            QProcessEnvironment killEnv = env;
            killEnv.insert(QStringLiteral("MX_CRASH_KILL_AFTER_DONE_MS"), QStringLiteral("3000"));
            Child c;
            c.start(exe, base, killEnv, true);
            c.p.waitForStarted(10000);
            (void)QTest::qWaitFor([&] { return c.p.state() == QProcess::NotRunning; }, 240000);
            if (c.p.state() != QProcess::NotRunning) c.p.kill();   // this child only
            c.p.waitForFinished(5000);
            const int n = countChecks(c);
            o.checkLines += n;
            log << QStringLiteral("start %1 (killed after DONE): %2 checks begun; %3").arg(k + 2).arg(n).arg(c.lastProgress);
            qInfo("%s", qPrintable(log.last()));
            if (!c.done) {
                o.error = QStringLiteral("start %1 did not finish: %2 %3").arg(k + 2).arg(c.lastProgress, c.errorLine);
                o.log = log.join(QLatin1Char('\n'));
                return o;
            }
        }
        Child c;
        c.start(exe, base, env, thrice);
        c.p.waitForStarted(10000);
        if (away) {   // [crashlie-618] held for its folder: it waits (no check ended, no DONE, no ERROR), then the folder is back
            (void)QTest::qWaitFor([&] { return c.done || !c.errorLine.isEmpty() || c.p.state() == QProcess::NotRunning; }, 8000);
            const QString held = c.lastProgress;
            log << QStringLiteral("held start (the folder away 8 s): %1").arg(held);
            qInfo("%s", qPrintable(log.last()));
            if (c.done || !c.errorLine.isEmpty() || c.p.state() == QProcess::NotRunning || !held.contains(QLatin1String("folder"))) {
                o.error = QStringLiteral("not held while its folder was away: %1 %2").arg(held, c.doneLine + c.errorLine);
                c.p.kill();
                c.p.waitForFinished(5000);
                o.log = log.join(QLatin1Char('\n'));
                return o;
            }
            if (!QDir().rename(gone, incoming)) { o.error = QStringLiteral("cannot put the incoming folder back"); c.p.kill(); c.p.waitForFinished(5000); return o; }
        }
        const int ms = int(qMin<qint64>(600000, 60000 + 3 * 1000 * size / qMax(1, rate)));
        (void)QTest::qWaitFor([&] { return c.done || !c.errorLine.isEmpty() || c.p.state() == QProcess::NotRunning; }, ms);
        if (c.p.state() != QProcess::NotRunning && !c.p.waitForFinished(60000)) c.p.kill();
        c.p.waitForFinished(5000);
        QCoreApplication::processEvents();
        log << QStringLiteral("last start: exit %1; %2 %3").arg(c.p.exitCode()).arg(c.lastProgress, c.lines.join(QLatin1String(" | ")).right(300));
        qInfo("%s", qPrintable(log.last().left(400)));
        if (!c.errorLine.isEmpty()) o.error = c.errorLine;
        o.done = c.done;
        o.doneLine = c.doneLine;
        o.status = c.statusLine;   // [crashlie-618]
        if (thrice) o.checkLines += countChecks(c);   // [crashlie-618] r2
        if (!o.done && o.error.isEmpty()) o.error = QStringLiteral("not finished in time: %1").arg(c.lastProgress);
    }
    if (o.done) {
        const QStringList f = o.doneLine.split(QLatin1Char(' '));
        o.sha1 = QByteArray::fromHex(f.value(1).toLatin1());
        o.path = f.mid(2).join(QLatin1Char(' '));
    }
    o.log = log.join(QLatin1Char('\n'));
    return o;
}

// [safe-1] the completion copy to the incoming folder on another volume (MX_TEST_COPY_MOVE) is
// killed in the middle: the incoming folder must never hold a half file under the download's name
void TstEngineCrash::movekill()
{
    const qint64 size = qint64(envInt("MX_CRASH_SIZE_MB", 40)) << 20;
    const QString root = m_root + QStringLiteral("/movekill");
    QDir(root).removeRecursively();
    QDir().mkpath(root);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("MX_TEST_COPY_MOVE"), QStringLiteral("1"));
    const QString exe = QCoreApplication::applicationDirPath() + QStringLiteral("/crash_child");
    const QStringList args = {QStringLiteral("--root"), root, QStringLiteral("--store"), QStringLiteral("whole"), QStringLiteral("--size"),
                              QString::number(size), QStringLiteral("--seed"), QString::number(m_seed), QStringLiteral("--rate"),
                              QString::number(64 << 20)};
    {
        QProcessEnvironment slow = env;
        slow.insert(QStringLiteral("MX_TEST_SLOW_WRITE_MS"), QStringLiteral("400"));   // 400 ms per 4 MB copied, ~0 per write
        Child c;
        c.start(exe, args, slow);
        QVERIFY(c.p.waitForStarted(10000));
        QVERIFY2(QTest::qWaitFor([&] { return c.lastProgress.contains(QLatin1String("Moving")) || c.done; }, 300000), qPrintable(c.lastProgress));
        QTest::qWait(1000);   // a part of the copy is written
        c.p.kill();
        c.p.waitForFinished(10000);
        QVERIFY2(!c.done, "the copy finished before the kill");
    }
    const QString target = root + QStringLiteral("/incoming/payload.bin");
    qInfo("after the kill: %s %s", QFileInfo::exists(target) ? "incoming/payload.bin exists," : "no incoming/payload.bin",
          QFileInfo::exists(target) ? qPrintable(QStringLiteral("%1 of %2 bytes").arg(QFileInfo(target).size()).arg(size)) : "");
    const bool halfFile = QFileInfo::exists(target) && QFileInfo(target).size() != size;
    Child c;
    c.start(exe, args, env);
    QVERIFY(c.p.waitForStarted(10000));
    QVERIFY2(QTest::qWaitFor([&] { return c.done || !c.errorLine.isEmpty() || c.p.state() == QProcess::NotRunning; }, 300000), qPrintable(c.lastProgress));
    c.p.waitForFinished(60000);
    const QByteArray want = QCryptographicHash::hash(randomBytes(size, m_seed), QCryptographicHash::Sha1);
    const QStringList f = c.doneLine.split(QLatin1Char(' '));
    QStringList names = QDir(root + QStringLiteral("/incoming")).entryList(QDir::Files | QDir::Hidden);
    qInfo("RESULT movekill whole: half file under the name after the kill: %s; the incoming folder now: %s; finished at %s",
          halfFile ? "YES" : "no", qPrintable(names.join(QStringLiteral(", "))), qPrintable(f.mid(2).join(QLatin1Char(' '))));
    QVERIFY2(c.done, qPrintable(c.errorLine + c.lastProgress));
    QCOMPARE(QByteArray::fromHex(f.value(1).toLatin1()), want);
    QVERIFY2(!halfFile, "a half copied file had the download's name");
    QCOMPARE(names, QStringList{QStringLiteral("payload.bin")});
    QCOMPARE(QCryptographicHash::hash(readFile(target), QCryptographicHash::Sha1), want);
}

void TstEngineCrash::listkill_data()
{
    QTest::addColumn<QString>("mode");
    QTest::addColumn<int>("after");
    // each write of a list: a sync of 3 s; the delete list of A first, then the kept list (B), then the delete list (C)
    QTest::newRow("first write running, the others queued") << QStringLiteral("remove") << 300;
    QTest::newRow("a later write running") << QStringLiteral("remove") << 4500;
    QTest::newRow("the last write running") << QStringLiteral("remove") << 7500;
    QTest::newRow("all written") << QStringLiteral("remove") << 15000;
    // [i77c-618] round 4: after: how late the window's thread takes the removal of the row (MX_TEST_ROWGONE_LATE_MS)
    QTest::newRow("the delete removed the file, the row not gone yet") << QStringLiteral("late") << 2000;
}

void TstEngineCrash::listkill()
{
#if !defined(Q_OS_LINUX)
    QSKIP("crash_child's slow syncs take the C library's calls: Linux");
#else
    QFETCH(QString, mode);
    QFETCH(int, after);
    const bool late = mode == QLatin1String("late");   // [i77c-618] round 4
    const QString root = m_root + QStringLiteral("/listkill-%1-%2").arg(mode).arg(after);
    QDir(root).removeRecursively();
    QDir().mkpath(root);
    const QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    const QString exe = QCoreApplication::applicationDirPath() + QStringLiteral("/crash_child");
    QStringList ids;
    {
        QProcessEnvironment first = env;
        if (late) first.insert(QStringLiteral("MX_TEST_ROWGONE_LATE_MS"), QString::number(after));
        Child c;
        c.start(exe, {QStringLiteral("--root"), root, QStringLiteral("--lists"), mode, QStringLiteral("--after"), QString::number(after)},
                first);
        QVERIFY(c.p.waitForStarted(10000));
        QVERIFY2(c.p.waitForFinished(120000), "the child was not killed");
        QCOMPARE(c.p.exitStatus(), QProcess::CrashExit);
        for (const QString &l : std::as_const(c.lines))
            if (l.startsWith(QLatin1String("REMOVED "))) ids = l.mid(8).split(QLatin1Char(' '));
        QVERIFY2(ids.size() == (late ? 1 : 3) && c.lines.contains(QStringLiteral("KILL")), qPrintable(c.lines.join(QLatin1Char('|'))));
    }
    if (late) {   // [i77c-618] round 4: started again twice: gone, and it stays gone
        for (int run = 1; run <= 2; ++run) {
            Child c;
            c.start(exe, {QStringLiteral("--root"), root, QStringLiteral("--lists"), QStringLiteral("check")}, env);
            QVERIFY(c.p.waitForStarted(10000));
            QVERIFY(c.p.waitForFinished(120000));
            QCOMPARE(c.p.exitCode(), 0);
            QStringList st;
            for (const QString &l : std::as_const(c.lines))
                if (l.startsWith(QLatin1String("STATE ") + ids.first() + QLatin1Char(' '))) st = l.split(QLatin1Char(' ')).mid(2);
            QVERIFY2(st.size() == 4, qPrintable(c.lines.join(QLatin1Char('|'))));
            qInfo("start %d after the kill: A, deleted (%s): in the list %s, kept %s, pending delete %s, its file there %s", run,
                  qPrintable(ids.first()), qPrintable(st.at(0)), qPrintable(st.at(1)), qPrintable(st.at(2)), qPrintable(st.at(3)));
            QVERIFY2(st.at(0) == QLatin1String("0"), "the deleted download is back in the list (its file is gone)");
            QVERIFY2(st.at(1) == QLatin1String("0"), "the deleted download is kept");
            QVERIFY2(st.at(3) == QLatin1String("0"), "the deleted download's file is there");
        }
        return;
    }
    Child c;
    c.start(exe, {QStringLiteral("--root"), root, QStringLiteral("--lists"), QStringLiteral("check")}, env);
    QVERIFY(c.p.waitForStarted(10000));
    QVERIFY(c.p.waitForFinished(120000));
    QCOMPARE(c.p.exitCode(), 0);
    QHash<QString, QStringList> state;
    for (const QString &l : std::as_const(c.lines))
        if (l.startsWith(QLatin1String("STATE "))) state.insert(l.section(QLatin1Char(' '), 1, 1), l.split(QLatin1Char(' ')).mid(2));
    for (int i = 0; i < 3; ++i) {
        const QStringList st = state.value(ids.at(i));
        QVERIFY2(st.size() == 4, qPrintable(c.lines.join(QLatin1Char('|'))));
        const bool inList = st.at(0) == QLatin1String("1"), kept = st.at(1) == QLatin1String("1"), pending = st.at(2) == QLatin1String("1"),
                   part = st.at(3) == QLatin1String("1");
        qInfo("%s (%s): in the list %d, kept %d, pending delete %d, its part file there %d", i == 1 ? "B, kept" : i == 0 ? "A, deleted" : "C, deleted",
              qPrintable(ids.at(i)), int(inList), int(kept), int(pending), int(part));
        QVERIFY2(int(inList) + int(kept) <= 1, "in the list and kept at once");
        if (i == 1) {
            QVERIFY2(inList || kept, "the kept download is nowhere: its partial data is forgotten");
            QVERIFY2(part, "the kept download's part file is gone");
        } else {
            QVERIFY2(!kept, "a deleted download is kept");
            QVERIFY2(inList || !part, "the deleted download's part file is left, known to nobody");
            QVERIFY2(!pending || inList || !part, "its delete is written down and not carried out");
        }
    }
#endif
}

// [safe-1] what the sync schedule costs: a part-file download from a local source as fast as the
// event loop delivers, in process, timed until the file is complete in the incoming folder
// (MX_BENCH_SIZE_MB, default 256; 3 runs, the median is reported)
void TstEngineCrash::throughput()
{
    const qint64 size = qint64(envInt("MX_BENCH_SIZE_MB", 512)) << 20;
    const int rateMb = envInt("MX_BENCH_RATE_MB", 100);   // a 1 Gbit/s link; 0 = as fast as the event loop
    const QByteArray data = randomBytes(size, 77);
    QList<double> link, total;
    for (int run = 0; run < 3; ++run) {
        Env env(QStringLiteral("bench"));
        auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges);
        SourceConfig c;
        c.data = data;
        c.bytesPerSec = rateMb > 0 ? rateMb << 20 : 0;
        c.chunk = 1 << 20;
        c.maxPending = 8;
        c.pref = 4 << 20;
        const SearchSource s = ov->addSource(QStringLiteral("octomx://bench"), c, QStringLiteral("30.0.0.3:4700"));
        env.engineUp();
        DownloadRequest r;
        r.name = QStringLiteral("bench.bin");
        r.size = size;
        r.hashes = hashesOf(data, 1);
        r.sources = {s};
        QElapsedTimer t;
        t.start();
        const QString id = env.engine->download(r);
        QVERIFY(QTest::qWaitFor([&] { return env.engine->debugInfo(id).value(QStringLiteral("writtenBytes")).toLongLong() >= size
                                             || env.info(id).state == TransferState::Verifying || env.info(id).state == TransferState::Completed; }, 300000));
        const double linkSecs = t.elapsed() / 1000.0;
        // then until the file is complete in the incoming folder: synced (after safe-1), checked, moved
        QVERIFY(env.waitDone(id, 300000));
        const double secs = t.elapsed() / 1000.0;
        const QVariantMap dbg = env.engine->debugInfo(id);
        link << double(size) / (1 << 20) / linkSecs;
        total << double(size) / (1 << 20) / secs;
        qInfo("throughput run %d: %lld MB written in %.2f s = %.1f MB/s, complete after %.2f s = %.1f MB/s", run + 1, size >> 20, linkSecs,
              link.last(), secs, total.last());
        env.engineDown(true);
        QDir(env.root).removeRecursively();
    }
    std::sort(link.begin(), link.end());
    std::sort(total.begin(), total.end());
    qInfo("RESULT throughput (source %d MB/s, %lld MB): written %.1f MB/s, complete %.1f MB/s (medians of 3)", rateMb, size >> 20, link.at(1),
          total.at(1));
}

QTEST_GUILESS_MAIN(TstEngineCrash)
#include "tst_engine_crash.moc"
