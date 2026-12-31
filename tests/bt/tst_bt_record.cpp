// SPDX-License-Identifier: GPL-3.0-or-later
// [small-611] A record, resume data or .torrent whose write fails (on Windows a scanner or an indexer that holds the file
// makes the replace fail) is written again: 1 s later, 5 s after that, then every 30 s, and once more at the close (at most
// 1 s for all). Always the newest state; a removed torrent gets nothing back; the log says it once per torrent and once
// when it worked. The failures come from a seam (bt::failWritesForTest) and, in heldByReader, from a reader that holds
// the file open (a failure on Windows, nothing on Linux and macOS). Generated files with invented names, 127.0.0.1 only.
#include <QtCore/QCryptographicHash>   // [readd-617] r8
#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMutex>

#include "bt_test_util.h"
#include "bt_common.h"

using namespace bttest;
namespace bt = mx::bt;

namespace {

QMutex g_logMutex;
QStringList g_log;
QtMessageHandler g_previous = nullptr;
QElapsedTimer g_clock;              // [drop3-612] since the start of the test case
qint64 g_firstUnwrittenMs = -1;     // when the first "cannot write the" came (g_clock), -1: not yet

void keepLog(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    {
        QMutexLocker l(&g_logMutex);
        g_log << msg;
        if (g_firstUnwrittenMs < 0 && msg.contains(QLatin1String("cannot write the"))) g_firstUnwrittenMs = g_clock.elapsed();
    }
    if (g_previous)
        g_previous(type, ctx, msg);
}

int logCount(const QString &part)
{
    QMutexLocker l(&g_logMutex);
    int n = 0;
    for (const QString &s : std::as_const(g_log))
        n += s.contains(part) ? 1 : 0;
    return n;
}

} // namespace

class TstBtRecord : public QObject {
    Q_OBJECT

    // one node with one paused torrent of a generated file; its record is on the disk
    struct Rig {
        std::unique_ptr<Node> n;
        QString id, record;
        QString root;     // [readd-617] r8
        QByteArray tor;   // [readd-617] r8
    };
    static void rig(Rig &r, const QString &name, bool waitRecord = true)
    {
        const QString root = freshDir(name);
        makeFile(root + QStringLiteral("/data/Quiet Harbour.bin"), 300 * 1024, 77);
        const QByteArray tor = makeTorrent(root + QStringLiteral("/data/Quiet Harbour.bin"), 16 * 1024);
        r.root = root;
        r.tor = tor;
        r.n = std::make_unique<Node>(root + QStringLiteral("/a"));
        r.n->create();
        QVERIFY(r.n->start());
        QString err;
        r.id = r.n->be->addTorrent(QString(), tor, root + QStringLiteral("/data"), true, {}, &err);
        QVERIFY2(!r.id.isEmpty(), qPrintable(err));
        r.record = r.n->profile + QStringLiteral("/bt/torrents/") + r.id + QStringLiteral(".json");
        if (waitRecord)
            QVERIFY(QTest::qWaitFor([&] { return QFileInfo::exists(r.record); }, 10000));
    }
    // read only when it is not written (a reader makes the write fail on Windows)
    static int priorityIn(const QString &record)
    {
        return QJsonDocument::fromJson(bt::readFile(record)).object().value(QStringLiteral("priority")).toInt();
    }
    // [readd-617] r8
    static bool foreignIn(const QString &record)
    {
        return QJsonDocument::fromJson(bt::readFile(record)).object().value(QStringLiteral("resumeForeign")).toBool();
    }
    // [readd-617] r8: a second torrent in the node of the rig (its record on the disk): restored by the same pass as any
    static QString another(Rig &r)
    {
        makeFile(r.root + QStringLiteral("/data/Calm Valley.bin"), 200 * 1024, 78);
        const QByteArray tor = makeTorrent(r.root + QStringLiteral("/data/Calm Valley.bin"), 16 * 1024);
        QString err;
        const QString id = r.n->be->addTorrent(QString(), tor, r.root + QStringLiteral("/data"), true, {}, &err);
        const QString record = r.n->profile + QStringLiteral("/bt/torrents/") + id + QStringLiteral(".json");
        if (id.isEmpty() || !QTest::qWaitFor([&] { return QFileInfo::exists(record); }, 10000))
            return QString();
        return id;
    }

private slots:
    void initTestCase()
    {
        g_clock.start();
        g_previous = qInstallMessageHandler(keepLog);
    }
    void init()
    {
        bt::failWritesForTest(QString(), 0);
        bt::failRemovesForTest(QString(), 0);   // [readd-617] r7
        QMutexLocker l(&g_logMutex);
        g_log.clear();
        g_firstUnwrittenMs = -1;
    }
    void cleanup()
    {
        bt::failWritesForTest(QString(), 0);
        bt::failRemovesForTest(QString(), 0);   // [readd-617] r7
    }

    // the record of a new torrent cannot be written: said once, tried at 1 s and 6 s, written when it can be
    void addWrittenLater()
    {
        bt::failWritesForTest(QStringLiteral(".json"), 1000);
        Rig r;
        rig(r, QStringLiteral("record-add"), false);
        // [drop3-612] counted from the first try that failed, not from the return of the add: on a busy machine the add
        // returned 2.5 s after that try, and the try at 6 s came 3.5 s after the return ("t.elapsed() >= 4000" failed)
        QVERIFY(QTest::qWaitFor([&] { QMutexLocker l(&g_logMutex); return g_firstUnwrittenMs >= 0; }, 10000));
        const qint64 first = [] { QMutexLocker l(&g_logMutex); return g_firstUnwrittenMs; }();
        QTest::qWait(int(qMax<qint64>(0, first + 3000 - g_clock.elapsed())));   // the first try and the one at 1 s failed
        QVERIFY2(g_clock.elapsed() - first < 5500, "the test looked too late (the try at 6 s may have come)");
        QVERIFY(!QFileInfo::exists(r.record));
        QCOMPARE(logCount(QStringLiteral("cannot write the record of \"%1\"").arg(r.id)), 1);   // once, though every write failed
        bt::failWritesForTest(QString(), 0);
        QVERIFY(QTest::qWaitFor([&] { return QFileInfo::exists(r.record); }, 10000));
        const qint64 after = g_clock.elapsed() - first;
        qInfo("written %lld ms after the first try", after);
        QVERIFY(after >= 5000);   // at the try 6 s after the first, not at once
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("is written now")) == 1; }, 2000));
        QCOMPARE(logCount(QStringLiteral("cannot write the record")), 1);
    }

    // two changes while it cannot be written: the newest is written, never the one before
    void newestState()
    {
        Rig r;
        rig(r, QStringLiteral("record-newest"));
        bt::failWritesForTest(QStringLiteral(".json"), 1000);
        r.n->be->setTorrentPriority(r.id, 1);
        QTest::qWait(300);
        r.n->be->setTorrentPriority(r.id, -1);
        // the failed write is said once; on a busy machine the first try came after a fixed 1.5 s (seen: the line 0 times)
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("cannot write the record")) >= 1; }, 15000));
        QTest::qWait(1500);
        QCOMPARE(logCount(QStringLiteral("cannot write the record")), 1);
        bt::failWritesForTest(QString(), 0);
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("is written now")) == 1; }, 10000));
        QCOMPARE(priorityIn(r.record), -1);
    }

    // removed while its record waits: the record does not come back
    void removedGetsNothingBack()
    {
        Rig r;
        rig(r, QStringLiteral("record-removed"));
        bt::failWritesForTest(QStringLiteral(".json"), 1000);
        r.n->be->setTorrentPriority(r.id, 1);
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("cannot write the record")) == 1; }, 5000));
        r.n->be->removeTorrent(r.id, false);
        QVERIFY(QTest::qWaitFor([&] { return !QFileInfo::exists(r.record); }, 5000));
        bt::failWritesForTest(QString(), 0);
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("is gone: what could not be written")) == 1; }, 10000));
        QTest::qWait(1000);
        QVERIFY(!QFileInfo::exists(r.record));
        QCOMPARE(logCount(QStringLiteral("is written now")), 0);
        r.n->destroy();
        QVERIFY(!QFileInfo::exists(r.record));
    }

    // a change whose write failed just before the close: the close writes it
    void closeWritesIt()
    {
        Rig r;
        rig(r, QStringLiteral("record-close"));
        bt::failWritesForTest(QStringLiteral(".json"), 1);
        r.n->be->setTorrentPriority(r.id, -1);
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("cannot write the record")) == 1; }, 5000));
        r.n->destroy();
        QCOMPARE(logCount(QStringLiteral("is written now")), 1);
        QCOMPARE(priorityIn(r.record), -1);
    }

    // it cannot be written at the close either: the close gives up after 1 s and says so
    void closeGivesUp()
    {
        Rig r;
        rig(r, QStringLiteral("record-giveup"));
        bt::failWritesForTest(QStringLiteral(".json"), 100000);
        r.n->be->setTorrentPriority(r.id, -1);
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("cannot write the record")) == 1; }, 5000));
        QElapsedTimer t;
        t.start();
        r.n->destroy();
        qInfo("closed in %lld ms", t.elapsed());
        QCOMPARE(logCount(QStringLiteral("torrents could not be written in 1 s")), 1);
        bt::failWritesForTest(QString(), 0);
        QCOMPARE(priorityIn(r.record), 0);   // as it was
    }

    // the resume data taken at the close cannot be written at once: the close writes it
    void resumeAtTheClose()
    {
        Rig r;
        rig(r, QStringLiteral("record-resume"));
        const QString resume = r.n->profile + QStringLiteral("/bt/torrents/") + r.id + QStringLiteral(".fastresume");
        QVERIFY(QTest::qWaitFor([&] { return QFileInfo::exists(resume); }, 15000));
        QTest::qWait(500);
        bt::failWritesForTest(QStringLiteral(".fastresume"), 1);
        r.n->destroy();
        QCOMPARE(logCount(QStringLiteral("cannot write the resume data")), 1);
        QCOMPARE(logCount(QStringLiteral("is written now")), 1);
        QVERIFY(QFileInfo(resume).size() > 0);
    }

    // a reader holds the record open while it changes: on Windows the write fails and is done after the reader let go
    void heldByReader()
    {
        Rig r;
        rig(r, QStringLiteral("record-reader"));
        {
            QFile reader(r.record);
            QVERIFY(reader.open(QIODevice::ReadOnly));
            r.n->be->setTorrentPriority(r.id, -1);
            QTest::qWait(2500);
#ifdef Q_OS_WIN
            QCOMPARE(logCount(QStringLiteral("cannot write the record")), 1);
#endif
        }
#ifdef Q_OS_WIN
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("is written now")) == 1; }, 10000));
#else
        QCOMPARE(logCount(QStringLiteral("cannot write the record")), 0);   // replaced under the reader
        // [i77c-618] written by the worker in its turn (a loaded machine: later than the 2.5 s above); no signal says so
        QVERIFY(QTest::qWaitFor([&] { return priorityIn(r.record) == -1; }, 15000));
#endif
        QCOMPARE(priorityIn(r.record), -1);
    }

    // [readd-617] r7: the record of a removed torrent cannot be removed at once (on Windows another program holds it open
    // without sharing its delete): said once, the mark <id>.gone is written beside it, it is removed at the try 1 s later
    // or the one 5 s after that, and the mark with it
    void removalDoneLater()
    {
        Rig r;
        rig(r, QStringLiteral("record-unremoved"));
        const QString mark = r.n->profile + QStringLiteral("/bt/torrents/") + r.id + QStringLiteral(".gone");
        bt::failRemovesForTest(r.id + QStringLiteral(".json"), 2);   // at the removal and at the try 1 s later
        r.n->be->removeTorrent(r.id, false);
        QVERIFY(QTest::qWaitFor([&] { return r.n->removed.contains(r.id); }, 10000));
        QCOMPARE(logCount(QStringLiteral("cannot remove what is left of the removed torrent \"%1\"").arg(r.id)), 1);
        QVERIFY(QFileInfo::exists(mark));
        QVERIFY(QTest::qWaitFor([&] { return !QFileInfo::exists(r.record); }, 15000));
        QVERIFY(QTest::qWaitFor([&] { return !QFileInfo::exists(mark); }, 2000));
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("is removed now; failed removals before: 2")) == 1; }, 2000));
        QCOMPARE(logCount(QStringLiteral("cannot remove what is left")), 1);
        r.n->destroy();
        QVERIFY(!QFileInfo::exists(r.record));
    }

    // [readd-617] r7: it cannot be removed before the close either: the next start does not restore it, it removes it
    void removalAfterAStop()
    {
        Rig r;
        rig(r, QStringLiteral("record-unremoved-stop"));
        const QString other = another(r);   // [readd-617] r8: restored in the same pass as the removed one would be
        QVERIFY(!other.isEmpty());
        const QString profile = r.n->profile;
        const QString mark = profile + QStringLiteral("/bt/torrents/") + r.id + QStringLiteral(".gone");
        bt::failRemovesForTest(r.id + QStringLiteral(".json"), 100000);
        r.n->be->removeTorrent(r.id, false);
        QVERIFY(QTest::qWaitFor([&] { return r.n->removed.contains(r.id); }, 10000));
        r.n->destroy();
        QCOMPARE(logCount(QStringLiteral("removed torrents still have files that cannot be removed")), 1);
        QVERIFY(QFileInfo::exists(r.record));
        QVERIFY(QFileInfo::exists(mark));
        bt::failRemovesForTest(QString(), 0);
        Node b(profile);
        b.create();
        QVERIFY(b.start());
        QVERIFY(!QFileInfo::exists(r.record));
        QVERIFY(!QFileInfo::exists(mark));
        QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(other); }, 10000));   // the restore has been told
        QVERIFY(!b.be->torrents().contains(r.id));
        QCOMPARE(logCount(QStringLiteral("was removed before and its files could not all go then")), 1);
    }

    // [readd-617] r7: a mark older than the record (an add of the id wrote its record after the mark, which could not be
    // removed then): the record is the add's, it is restored and the mark goes
    void markOlderThanTheRecord()
    {
        Rig r;
        rig(r, QStringLiteral("record-old-mark"));
        const QString profile = r.n->profile;
        r.n->destroy();
        const QString mark = profile + QStringLiteral("/bt/torrents/") + r.id + QStringLiteral(".gone");
        {
            QFile f(mark);
            QVERIFY(f.open(QIODevice::WriteOnly) && f.write("removed\n") > 0 && f.flush());
            QVERIFY(f.setFileTime(QFileInfo(r.record).lastModified().addSecs(-60), QFileDevice::FileModificationTime));
        }
        Node b(profile);
        b.create();
        QVERIFY(b.start());
        QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(r.id); }, 10000));
        QVERIFY(!QFileInfo::exists(mark));
        QVERIFY(QFileInfo::exists(r.record));
    }

    // [rev-readd-617 r7] the mark and the record of an add since have the same time (a file system that keeps times to 2 s,
    // FAT/exFAT, or 1 s, HFS+: the id removed and added again at once, and the mark could not be removed at the add,
    // forgetGone). The record is the add's: it is restored, never removed (red at 46531a70: a tie counts as "removed")
    void revMarkAsOldAsTheRecordKeepsTheAdd()
    {
        Rig r;
        rig(r, QStringLiteral("record-tie-mark"));
        const QString profile = r.n->profile;
        r.n->destroy();
        const QString mark = profile + QStringLiteral("/bt/torrents/") + r.id + QStringLiteral(".gone");
        {
            QFile f(mark);
            QVERIFY(f.open(QIODevice::WriteOnly) && f.write("removed\n") > 0 && f.flush());
            QVERIFY(f.setFileTime(QFileInfo(r.record).lastModified(), QFileDevice::FileModificationTime));
        }
        QCOMPARE(QFileInfo(mark).lastModified(), QFileInfo(r.record).lastModified());
        Node b(profile);
        b.create();
        QVERIFY(b.start());
        QVERIFY2(QFileInfo::exists(r.record), "the record of the add since was removed");
        QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(r.id); }, 10000));
    }

    // [rev-readd-617 r7] a file in the folder of the torrents that is not a mark of a torrent ("rowless.gone", hand-made or
    // of another program): it removes no other file of that name (rowless.json is the note of the torrents without a row)
    void revGoneOfNoTorrentRemovesNothing()
    {
        Rig r;
        rig(r, QStringLiteral("record-odd-gone"));
        const QString profile = r.n->profile;
        r.n->destroy();
        const QString dir = profile + QStringLiteral("/bt/torrents/");
        {
            QFile n(dir + QStringLiteral("notes.json"));
            QVERIFY(n.open(QIODevice::WriteOnly) && n.write("{}") > 0);
            QFile g(dir + QStringLiteral("notes.gone"));
            QVERIFY(g.open(QIODevice::WriteOnly) && g.write("removed\n") > 0);
        }
        Node b(profile);
        b.create();
        QVERIFY(b.start());
        QVERIFY2(QFileInfo::exists(dir + QStringLiteral("notes.json")), "a .gone file of no torrent removed a file of its name");
    }

    // [readd-617] r8: the mark decides by the bytes of the record, never by a time. Case "named": it holds the SHA-1 of the
    // record on the disk and is a minute older than it: the record is the removed one, it and its resume data go, nothing
    // is restored. Case "none": it says the record was gone at the removal, a record is there: a later add's, it stays
    void markDecidesByContent_data()
    {
        QTest::addColumn<bool>("named");
        QTest::newRow("named") << true;
        QTest::newRow("none") << false;
    }
    void markDecidesByContent()
    {
        QFETCH(bool, named);
        Rig r;
        rig(r, named ? QStringLiteral("record-mark-named") : QStringLiteral("record-mark-none"));
        const QString other = another(r);
        QVERIFY(!other.isEmpty());
        const QString profile = r.n->profile;
        r.n->destroy();
        const QString dir = profile + QStringLiteral("/bt/torrents/");
        const QString mark = dir + r.id + QStringLiteral(".gone");
        const QString resume = dir + r.id + QStringLiteral(".fastresume");
        QVERIFY(QFileInfo::exists(resume));
        {
            const QByteArray sha = QCryptographicHash::hash(bt::readFile(r.record), QCryptographicHash::Sha1).toHex();
            QFile f(mark);
            QVERIFY(f.open(QIODevice::WriteOnly) && f.write("removed\nrecord " + (named ? sha : QByteArray("none")) + '\n') > 0 && f.flush());
            QVERIFY(f.setFileTime(QFileInfo(r.record).lastModified().addSecs(-60), QFileDevice::FileModificationTime));
        }
        Node b(profile);
        b.create();
        QVERIFY(b.start());
        QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(other); }, 10000));
        QVERIFY(!QFileInfo::exists(mark));
        QCOMPARE(b.be->torrents().contains(r.id), !named);
        QCOMPARE(QFileInfo::exists(r.record), !named);
        QCOMPARE(QFileInfo::exists(resume), !named);
    }

    // [readd-617] r8: a ".gone" file of no torrent that even names the SHA-1 of the file of its name ("notes.json"): no
    // torrent's mark (the names of the records only, 40 or 64 hex digits), it removes nothing
    void goneOfNoTorrentNamingItsFile()
    {
        Rig r;
        rig(r, QStringLiteral("record-odd-gone-named"));
        const QString profile = r.n->profile;
        r.n->destroy();
        const QString dir = profile + QStringLiteral("/bt/torrents/");
        {
            QFile n(dir + QStringLiteral("notes.json"));
            QVERIFY(n.open(QIODevice::WriteOnly) && n.write("{}") > 0);
            QFile g(dir + QStringLiteral("notes.gone"));
            QVERIFY(g.open(QIODevice::WriteOnly) && g.write("removed\nrecord " + QCryptographicHash::hash("{}", QCryptographicHash::Sha1).toHex() + '\n') > 0);
        }
        Node b(profile);
        b.create();
        QVERIFY(b.start());
        QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(r.id); }, 10000));   // the start is through
        QVERIFY2(QFileInfo::exists(dir + QStringLiteral("notes.json")), "a .gone file of no torrent removed a file of its name");
        QVERIFY(QFileInfo::exists(dir + QStringLiteral("notes.gone")));   // not a mark: left as it is
    }

    // [readd-617] r8: the resume data of an earlier add of the id can be neither removed nor replaced at the add (on Windows
    // another program holds it), not even at the close: the add's record says so, the next start never takes it (it checks
    // the files), and the add's own resume data ends that
    void foreignResumeNeverTaken()
    {
        Rig r;
        rig(r, QStringLiteral("record-foreign-resume"));
        const QString profile = r.n->profile;
        const QString resume = profile + QStringLiteral("/bt/torrents/") + r.id + QStringLiteral(".fastresume");
        QVERIFY(QTest::qWaitFor([&] { return QFileInfo(resume).size() > 0; }, 15000));
        QTest::qWait(500);
        const QByteArray old = bt::readFile(resume);
        bt::failRemovesForTest(r.id + QStringLiteral(".fastresume"), 100000);
        bt::failWritesForTest(QStringLiteral(".fastresume"), 100000);
        r.n->be->removeTorrent(r.id, false);
        QVERIFY(QTest::qWaitFor([&] { return r.n->removed.contains(r.id); }, 10000));
        QString err;
        QCOMPARE(r.n->be->addTorrent(QString(), r.tor, r.root + QStringLiteral("/data"), true, {}, &err), r.id);
        QVERIFY2(QTest::qWaitFor([&] { return foreignIn(r.record); }, 10000), "the add's record does not say that the resume data is not its own");
        QCOMPARE(logCount(QStringLiteral("the resume data of an earlier add cannot be removed")), 1);
        r.n->destroy();
        QCOMPARE(bt::readFile(resume), old);   // the earlier add's, still there
        QVERIFY(foreignIn(r.record));
        bt::failRemovesForTest(QString(), 0);
        bt::failWritesForTest(QString(), 0);
        Node b(profile);
        b.create();
        QVERIFY(b.start());
        QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().contains(r.id); }, 10000));
        QCOMPARE(logCount(QStringLiteral("the resume data there is of an earlier add: not used")), 1);
        b.destroy();   // the close writes its own
        QVERIFY(QFileInfo(resume).size() > 0);
        QVERIFY2(!foreignIn(r.record), "the add's own resume data did not end it");
    }

    // [readd-617] r8: the .torrent of an add cannot be written at the add: said, written again, the record is not taken for
    // one with its .torrent (a start of a record of a .torrent with neither it nor resume data cannot restore it)
    void torrentFileWrittenLater()
    {
        bt::failWritesForTest(QStringLiteral(".torrent"), 1);
        Rig r;
        rig(r, QStringLiteral("record-torrent-file"));
        const QString tf = r.n->profile + QStringLiteral("/bt/torrents/") + r.id + QStringLiteral(".torrent");
        QVERIFY(QTest::qWaitFor([&] { return logCount(QStringLiteral("cannot write the .torrent of")) == 1; }, 10000));
        QVERIFY(QTest::qWaitFor([&] { return QFileInfo::exists(tf) && logCount(QStringLiteral("is written now")) == 1; }, 15000));
    }

    // [readd-617] r7: a reader holds the record of a torrent while it is removed: on Windows the removal fails and is done
    // after the reader let go (on Linux and macOS the record goes under the reader)
    void removedWhileHeldByReader()
    {
        Rig r;
        rig(r, QStringLiteral("record-unremoved-reader"));
        {
            QFile reader(r.record);
            QVERIFY(reader.open(QIODevice::ReadOnly));
            r.n->be->removeTorrent(r.id, false);
            QVERIFY(QTest::qWaitFor([&] { return r.n->removed.contains(r.id); }, 10000));
#ifdef Q_OS_WIN
            QCOMPARE(logCount(QStringLiteral("cannot remove what is left")), 1);
            QVERIFY(QFileInfo::exists(r.record));
#else
            QCOMPARE(logCount(QStringLiteral("cannot remove what is left")), 0);
            QVERIFY(!QFileInfo::exists(r.record));
#endif
        }
        QVERIFY(QTest::qWaitFor([&] { return !QFileInfo::exists(r.record); }, 15000));
        r.n->destroy();
        QVERIFY(!QFileInfo::exists(r.record));
    }
};

QTEST_GUILESS_MAIN(TstBtRecord)
#include "tst_bt_record.moc"
