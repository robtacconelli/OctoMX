// SPDX-License-Identifier: GPL-3.0-or-later
// [up-1] The end of an upload row tells the truth: "Complete" only when the whole file went out,
// "Finished" for an upload that ended normally with a part of it (one range of a multi-source
// download, a Gnutella / eD2k request), the plugin's own last word when it gave one ("Stopped by
// the other side: ...", "Cancelled by remote (...)", "Connection closed"), no rate after the end.
// [uprow-618] One row per user and file: the next upload of the same user on the same file (a new id of the plugin)
// goes on in the ended row of the one before; the rows below feed the tracker as the networks do.
#include <functional>

#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QElapsedTimer>
#include <QtCore/QSet>
#include <QtTest/QSignalSpy>
#include <QtCore/QTemporaryDir>
#include <QtTest/QTest>

#include "core/database.h"
#include "core/library.h"
#include "core/upload_tracker.h"
#include "fake_plugin.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"

using namespace mx;
using namespace mx::test;

// [uprow-618] a plugin with a queue: what Start Transfer and the priority ask of it
class QueuePlugin : public FakePlugin {
public:
    using FakePlugin::FakePlugin;
    QStringList startedUploads;
    QHash<QString, int> priorities;
    bool startUploadNow(const QString &uploadId) override { startedUploads << uploadId; return true; }
    bool setUploadPriority(const QString &uploadId, int priority) override { priorities.insert(uploadId, priority); return true; }
};

// a network that, asked to stop an upload, ends it and has the next one of that user at once (inside the call)
class AtOncePlugin : public QueuePlugin {
public:
    using QueuePlugin::QueuePlugin;
    std::function<void(const QString &)> onCancel;
    void cancelUpload(const QString &uploadId) override
    {
        QueuePlugin::cancelUpload(uploadId);
        if (onCancel) onCancel(uploadId);
    }
};

class TstUploadRows : public QObject {
    Q_OBJECT
    SimpleSettings settings;
    TransferInfo row(const QString &id, qint64 size, qint64 done)
    {
        TransferInfo t;
        t.id = id;
        t.name = QStringLiteral("generated-test-file.bin");
        t.size = size;
        t.done = done;
        t.state = TransferState::Transferring;
        t.statusText = mx::ShownText::untyped(QStringLiteral("Uploading"));
        t.rateUpBps = 250 * 1024;
        return t;
    }
    TransferInfo end(UploadTracker &tr, const QString &id)
    {
        for (const TransferInfo &t : tr.uploads())
            if (t.id.endsWith(id)) return t;
        return {};
    }

private slots:
    void initTestCase()
    {
        registerMetaTypes();
        settings.setValue(keys::transfers::AutoClearUploads, false);
    }

    // [iss-47] round 2, audit point 4: an upload that ends is one line in the log (network, bytes, time, how it ended:
    // no name, no address); per network the bytes and the uploads are counted, kept with the other totals
    void perNetworkTotals()
    {
        QTemporaryDir dir;
        Database db;
        QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
        static QStringList lines;
        lines.clear();
        const QtMessageHandler prev = qInstallMessageHandler([](QtMsgType, const QMessageLogContext &, const QString &m) { lines << m; });
        {
            UploadTracker tr(&settings);
            tr.setDatabase(&db);
            FakePlugin ed(Net::ED2K, NetworkPlugin::CanServe), gn(Net::Gnutella, NetworkPlugin::CanServe);
            tr.attach(&ed);
            tr.attach(&gn);
            TransferInfo a = row(QStringLiteral("a"), 5000, 1000);
            a.peer.name = QStringLiteral("sample-peer");
            a.peer.address = QStringLiteral("192.0.2.7:4662");
            ed.emitUpload(a);
            ed.emitUploadFinished(QStringLiteral("a"));
            TransferInfo b = row(QStringLiteral("b"), 300, 300);
            gn.emitUpload(b);
            gn.emitUploadFinished(QStringLiteral("b"));
            ed.emitUpload(row(QStringLiteral("c"), 5000, 0));   // waited in the queue only: no upload
            ed.emitUploadFinished(QStringLiteral("c"));
            TransferInfo d = row(QStringLiteral("d"), 5000, 200);
            ed.emitUpload(d);
            d.state = TransferState::Cancelled;
            ed.emitUpload(d);
            ed.emitUploadFinished(QStringLiteral("d"));
            const auto t = tr.uploadTotals();
            QCOMPARE(t.value(Net::ED2K).bytes, qint64(1200));
            QCOMPARE(t.value(Net::ED2K).sessions, qint64(2));
            QCOMPARE(t.value(Net::ED2K).bytesThisRun, qint64(1200));
            QCOMPARE(t.value(Net::Gnutella).bytes, qint64(300));
            QCOMPARE(t.value(Net::Gnutella).sessionsThisRun, qint64(1));
            QCOMPARE(t.value(Net::BitTorrent).sessions, qint64(0));
        }
        qInstallMessageHandler(prev);
        const QString all = lines.join(QLatin1Char('\n'));
        QVERIFY2(all.contains(QStringLiteral("upload ended: ed2k 1000 bytes in")), qPrintable(all));
        QVERIFY2(all.contains(QStringLiteral("upload ended: Gnut 300 bytes in")) && all.contains(QStringLiteral("whole file")), qPrintable(all));
        QVERIFY2(all.contains(QStringLiteral("upload ended: ed2k 200 bytes in")) && all.contains(QStringLiteral("cancelled")), qPrintable(all));
        QVERIFY(!all.contains(QStringLiteral("generated-test-file")) && !all.contains(QStringLiteral("192.0.2.7")) && !all.contains(QStringLiteral("sample-peer")));
        db.flush();
        UploadTracker again(&settings);   // the next run: saved
        again.setDatabase(&db);
        QCOMPARE(again.uploadTotals().value(Net::ED2K).bytes, qint64(1200));
        QCOMPARE(again.uploadTotals().value(Net::ED2K).sessions, qint64(2));
        QCOMPARE(again.uploadTotals().value(Net::ED2K).bytesThisRun, qint64(0));
        QCOMPARE(again.uploadTotals().value(Net::Gnutella).sessions, qint64(1));
    }

    void wholeFileIsComplete()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::Overlay, NetworkPlugin::CanServe);
        tr.attach(&p);
        p.emitUpload(row(QStringLiteral("w"), 1000, 1000));
        p.emitUploadFinished(QStringLiteral("w"));
        const TransferInfo t = end(tr, QStringLiteral("w"));
        QCOMPARE(t.state, TransferState::Completed);
        QCOMPARE(t.statusText, QStringLiteral("Complete"));
        QCOMPARE(t.rateUpBps, 0);
    }

    // the owner's row: 10 MB of 2.7 GB, then the plugin said nothing more: not "Complete"
    void partEndedIsFinished()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::Overlay, NetworkPlugin::CanServe);
        tr.attach(&p);
        p.emitUpload(row(QStringLiteral("p"), 2710LL * 1000 * 1000, 10LL * 1000 * 1000));
        p.emitUploadFinished(QStringLiteral("p"));
        const TransferInfo t = end(tr, QStringLiteral("p"));
        QCOMPARE(t.statusText, QStringLiteral("Finished"));
        QCOMPARE(t.done, 10LL * 1000 * 1000);
        QCOMPARE(t.rateUpBps, 0);
        // a plugin that reported "Complete" for a part is corrected too
        TransferInfo c = row(QStringLiteral("c"), 5000, 100);
        p.emitUpload(c);
        c.state = TransferState::Completed;
        c.statusText = mx::ShownText::untyped(QStringLiteral("Complete"));
        p.emitUpload(c);
        p.emitUploadFinished(QStringLiteral("c"));
        QCOMPARE(end(tr, QStringLiteral("c")).statusText, QStringLiteral("Finished"));
    }

    void pluginsLastWordKept()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::Overlay, NetworkPlugin::CanServe);
        tr.attach(&p);
        const QList<QPair<TransferState, QString>> words{
            {TransferState::Error, QStringLiteral("Stopped by the other side: File Mismatch: a block failed the check")},
            {TransferState::Cancelled, QStringLiteral("Cancelled by remote (download paused)")},
            {TransferState::Completed, QStringLiteral("Finished")},
            {TransferState::Error, QStringLiteral("Connection closed")},
            {TransferState::Error, QStringLiteral("Disconnected")}};
        int n = 0;
        for (const auto &w : words) {
            const QString id = QStringLiteral("k%1").arg(++n);
            TransferInfo t = row(id, 2000000, 500000);
            p.emitUpload(t);
            t.state = w.first;
            t.statusText = mx::ShownText::untyped(w.second);
            t.rateUpBps = 0;
            p.emitUpload(t);
            p.emitUploadFinished(id);
            const TransferInfo e = end(tr, id);
            QCOMPARE(e.statusText, w.second);
            QCOMPARE(e.state, w.first);
            QCOMPARE(e.rateUpBps, 0);
            QCOMPARE(e.done, qint64(500000));
        }
    }
    // ------------------------------------------------------------------ [uprow-618] one row per user and file
private:
    // a report of an upload as a network gives it: the user by its id, the file by a hash and its size
    static TransferInfo up(const QString &id, const QString &user, char file, qint64 size, qint64 done, TransferState st,
                           const QString &text = QString())
    {
        TransferInfo t;
        t.id = id;
        t.name = QStringLiteral("Sample Show %1.avi").arg(QLatin1Char(file));
        t.size = size;
        t.done = done;
        t.state = st;
        t.statusText = mx::ShownText::untyped(!text.isEmpty() ? text : st == TransferState::Transferring ? QStringLiteral("Uploading")
                                                                      : st == TransferState::Queued     ? QStringLiteral("Queued (position 1 of 2)")
                                                                                                        : QString());
        t.rateUpBps = st == TransferState::Transferring ? 100 * 1024 : 0;
        t.hashes.ed2k = QByteArray(16, file);
        t.peer.id = user;
        t.peer.name = user;
        TransferSource s;
        s.user = t.peer;
        s.bytes = done;
        t.sources = {s};
        return t;
    }
    // one session as eD2k runs it: queued, uploading, ended (the row's last word "Finished" comes from the tracker)
    static void session(FakePlugin &p, const QString &id, const QString &user, char file, qint64 size, qint64 sent)
    {
        p.emitUpload(up(id, user, file, size, 0, TransferState::Queued));
        p.emitUpload(up(id, user, file, size, sent / 2, TransferState::Transferring));
        p.emitUpload(up(id, user, file, size, sent, TransferState::Transferring));
        p.emitUpload(up(id, user, file, size, sent, TransferState::Completed, QStringLiteral("Finished")));
        p.emitUploadFinished(id);
    }
    struct Seen {
        QSignalSpy added, changed, removed;
        explicit Seen(UploadTracker &tr)
            : added(&tr, &UploadTracker::uploadAdded), changed(&tr, &UploadTracker::uploadChanged), removed(&tr, &UploadTracker::uploadRemoved) {}
    };

private slots:
    // two and three sessions of one user on one file: one row, its Size the sum, its status the session's
    void sessionsOfOneUserAreOneRow()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::ED2K, NetworkPlugin::CanServe);
        tr.attach(&p);
        Seen seen(tr);
        const qint64 size = 698LL << 20, part = 9728000 + 20480;
        session(p, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', size, part);
        QCOMPARE(tr.uploads().size(), 1);
        const TransferInfo first = tr.uploads().first();
        QCOMPARE(first.id, QStringLiteral("up:ed2k:s1"));
        QCOMPARE(first.statusText, QStringLiteral("Finished"));
        QCOMPARE(first.done, part);
        QVERIFY(first.completed.isValid());
        QTest::qWait(20);   // (the next session begins at another time than the first)
        // the second session waits for its turn: the same row, queued, with what it had
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', size, 0, TransferState::Queued));
        QCOMPARE(tr.uploads().size(), 1);
        TransferInfo row = tr.uploads().first();
        QCOMPARE(row.id, first.id);
        QCOMPARE(row.state, TransferState::Queued);
        QCOMPARE(row.statusText, QStringLiteral("Queued (position 1 of 2)"));
        QCOMPARE(row.done, part);
        QCOMPARE(row.rateUpBps, 0);
        QCOMPARE(row.added, first.added);
        QCOMPARE(tr.activeCount(), 1);
        QCOMPARE(tr.inContactCount(), 1);
        // it runs: the sum, the session's speed
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', size, 5000, TransferState::Transferring));
        row = tr.uploads().first();
        QCOMPARE(row.state, TransferState::Transferring);
        QCOMPARE(row.statusText, QStringLiteral("Uploading"));
        QCOMPARE(row.done, part + 5000);
        QCOMPARE(row.sources.value(0).bytes, part + 5000);
        QCOMPARE(row.rateUpBps, 100 * 1024);
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', size, part, TransferState::Completed, QStringLiteral("Finished")));
        p.emitUploadFinished(QStringLiteral("s2"));
        row = tr.uploads().first();
        QCOMPARE(row.statusText, QStringLiteral("Finished"));
        QCOMPARE(row.state, TransferState::Completed);
        QCOMPARE(row.done, 2 * part);
        QCOMPARE(row.rateUpBps, 0);
        QCOMPARE(tr.activeCount(), 0);
        // a third
        session(p, QStringLiteral("s3"), QStringLiteral("user_a"), 'A', size, 1234);
        QCOMPARE(tr.uploads().size(), 1);
        row = tr.uploads().first();
        QCOMPARE(row.id, first.id);
        QCOMPARE(row.done, 2 * part + 1234);
        QCOMPARE(row.added, first.added);
        QCOMPARE(row.statusText, QStringLiteral("Finished"));
        // to the interface: one row came, none left, and every word of it had the row's id
        QCOMPARE(seen.added.size(), 1);
        QCOMPARE(seen.removed.size(), 0);
        for (const QList<QVariant> &c : seen.changed) QCOMPARE(c.first().value<TransferInfo>().id, first.id);
        tr.clearFinished();   // and the row is one row to "Clear Complete"
        QCOMPARE(tr.uploads().size(), 0);
        QCOMPARE(seen.removed.size(), 1);
    }

    // another user on the file, the user on another file, the user on another network: a row each
    void otherUserFileOrNetworkIsAnotherRow()
    {
        UploadTracker tr(&settings);
        FakePlugin ed(Net::ED2K, NetworkPlugin::CanServe), e3(Net::Ed3k, NetworkPlugin::CanServe);
        tr.attach(&ed);
        tr.attach(&e3);
        session(ed, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 5000, 1000);
        session(ed, QStringLiteral("s2"), QStringLiteral("user_b"), 'A', 5000, 1000);   // another user
        QCOMPARE(tr.uploads().size(), 2);
        session(ed, QStringLiteral("s3"), QStringLiteral("user_a"), 'B', 5000, 1000);   // another file
        QCOMPARE(tr.uploads().size(), 3);
        session(e3, QStringLiteral("s4"), QStringLiteral("user_a"), 'A', 5000, 1000);   // another network
        QCOMPARE(tr.uploads().size(), 4);
        session(ed, QStringLiteral("s5"), QStringLiteral("user_a"), 'A', 6000, 1000);   // the hash, another size: not that file
        QCOMPARE(tr.uploads().size(), 5);
        // and each of them goes on in its own row
        session(ed, QStringLiteral("s6"), QStringLiteral("user_b"), 'A', 5000, 10);
        session(ed, QStringLiteral("s7"), QStringLiteral("user_a"), 'B', 5000, 20);
        session(e3, QStringLiteral("s8"), QStringLiteral("user_a"), 'A', 5000, 30);
        session(ed, QStringLiteral("s9"), QStringLiteral("user_a"), 'A', 5000, 40);
        QCOMPARE(tr.uploads().size(), 5);
        QCOMPARE(end(tr, QStringLiteral(":s1")).done, qint64(1040));
        QCOMPARE(end(tr, QStringLiteral(":s2")).done, qint64(1010));
        QCOMPARE(end(tr, QStringLiteral(":s3")).done, qint64(1020));
        QCOMPARE(end(tr, QStringLiteral(":s4")).done, qint64(1030));
        QCOMPARE(end(tr, QStringLiteral(":s5")).done, qint64(1000));
        QCOMPARE(end(tr, QStringLiteral(":s2")).peer.id, QStringLiteral("user_b"));
        QCOMPARE(end(tr, QStringLiteral(":s3")).name, QStringLiteral("Sample Show B.avi"));
        QCOMPARE(end(tr, QStringLiteral(":s4")).networks, QList<Net>{Net::Ed3k});
    }

    // a row the user cleared (or the clock took) is gone: the next session is a new row from zero
    void clearedRowStartsAnew()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::ED2K, NetworkPlugin::CanServe);
        tr.attach(&p);
        Seen seen(tr);
        session(p, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 5000, 1000);
        session(p, QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 5000, 1000);
        QCOMPARE(tr.uploads().first().done, qint64(2000));
        tr.clearUpload(tr.uploads().first().id);
        QCOMPARE(tr.uploads().size(), 0);
        session(p, QStringLiteral("s3"), QStringLiteral("user_a"), 'A', 5000, 300);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().id, QStringLiteral("up:ed2k:s3"));
        QCOMPARE(tr.uploads().first().done, qint64(300));
        QCOMPARE(seen.added.size(), 2);
        tr.clearFinished();   // "Clear Complete"
        session(p, QStringLiteral("s4"), QStringLiteral("user_a"), 'A', 5000, 70);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().id, QStringLiteral("up:ed2k:s4"));
        QCOMPARE(tr.uploads().first().done, qint64(70));
        // a word of a session of the cleared rows changes nothing in the new one
        p.emitUploadFinished(QStringLiteral("s1"));
        p.emitUploadFinished(QStringLiteral("s3"));
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().done, qint64(70));
        // and a plugin that gives an id again after its row was cleared has a new upload ([iss-1]: the core once
        // dropped every report of such an upload)
        tr.clearFinished();
        QCOMPARE(tr.uploads().size(), 0);
        session(p, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 5000, 90);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().id, QStringLiteral("up:ed2k:s1"));
        QCOMPARE(tr.uploads().first().done, qint64(90));
        session(p, QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 5000, 10);   // (an id of the cleared row's second session)
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().done, qint64(100));
    }

    // a session that ended with a reason (the network's own last word), then the next one: the row says the reason
    // while nothing runs, the session's state once the next one is there, and the reason of that one's end after it
    void endTextThenTheNextSession()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::Overlay, NetworkPlugin::CanServe);
        tr.attach(&p);
        struct End { TransferState state; QString text; };
        const QList<End> ends{{TransferState::Error, QStringLiteral("Stopped: the client took the data too slowly")},
                              {TransferState::Cancelled, QStringLiteral("Cancelled by the client")},
                              {TransferState::TimedOut, QStringLiteral("Timed out")}};
        qint64 total = 0;
        int n = 0;
        for (const End &e : ends) {
            const QString id = QStringLiteral("e%1").arg(++n);
            p.emitUpload(up(id, QStringLiteral("user_a"), 'A', 9000, 100, TransferState::Transferring));
            QCOMPARE(tr.uploads().size(), 1);
            QCOMPARE(tr.uploads().first().statusText, QStringLiteral("Uploading"));
            QCOMPARE(tr.uploads().first().state, TransferState::Transferring);
            QCOMPARE(tr.uploads().first().done, total + 100);
            p.emitUpload(up(id, QStringLiteral("user_a"), 'A', 9000, 250, e.state, e.text));
            p.emitUploadFinished(id);
            total += 250;
            QCOMPARE(tr.uploads().size(), 1);
            const TransferInfo row = tr.uploads().first();
            QCOMPARE(row.id, QStringLiteral("up:OctoMX:e1").replace(QStringLiteral("OctoMX"), netShortName(Net::Overlay)));
            QCOMPARE(row.statusText, e.text);
            QCOMPARE(row.state, e.state);
            QCOMPARE(row.done, total);
            QCOMPARE(row.rateUpBps, 0);
        }
        session(p, QStringLiteral("e9"), QStringLiteral("user_a"), 'A', 9000, 50);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().statusText, QStringLiteral("Finished"));
        QCOMPARE(tr.uploads().first().state, TransferState::Completed);
        QCOMPARE(tr.uploads().first().done, total + 50);
    }

    // [glue-3] a client that only waited and left makes no row: in a row that had ended before, it leaves that end
    // (its text, its figures, nothing counted), and the clock of "Clear ... after" counts from that end
    void onlyWaitedLeavesTheRowAsItHadEnded()
    {
        SimpleSettings s;
        s.setValue(keys::transfers::AutoClearUploads, false);
        s.setValue(keys::transfers::ClearIncompleteUploads, true);
        s.setValue(keys::transfers::ClearIncompleteUploadsSec, 2);
        UploadTracker tr(&s);
        FakePlugin p(Net::ED2K, NetworkPlugin::CanServe);
        tr.attach(&p);
        Seen seen(tr);
        QElapsedTimer sinceEnd;
        p.emitUpload(up(QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 9000, 500, TransferState::Transferring));
        p.emitUpload(up(QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 9000, 500, TransferState::Error, QStringLiteral("Stopped: the file is no longer shared")));
        p.emitUploadFinished(QStringLiteral("s1"));
        sinceEnd.start();
        const TransferInfo ended = tr.uploads().first();
        const auto before = tr.uploadTotals().value(Net::ED2K);
        QCOMPARE(before.sessions, qint64(1));
        QTest::qWait(700);
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 9000, 0, TransferState::Queued));
        QCOMPARE(tr.uploads().first().state, TransferState::Queued);
        // queued again: not a row of "Clear Incomplete", and the clock does not take it at the old end's time
        tr.clearFinished();
        QTest::qWait(2000);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().state, TransferState::Queued);
        QVERIFY(sinceEnd.elapsed() > 2000);
        p.emitUploadFinished(QStringLiteral("s2"));   // left the queue without a byte
        QCOMPARE(seen.removed.size(), 0);
        QCOMPARE(tr.uploads().size(), 1);
        const TransferInfo back = tr.uploads().first();
        QCOMPARE(back.id, ended.id);
        QCOMPARE(back.state, TransferState::Error);
        QCOMPARE(back.statusText, QStringLiteral("Stopped: the file is no longer shared"));
        QCOMPARE(back.done, qint64(500));
        QCOMPARE(back.completed, ended.completed);
        QCOMPARE(tr.uploadTotals().value(Net::ED2K).sessions, before.sessions);
        QCOMPARE(tr.uploadTotals().value(Net::ED2K).bytes, before.bytes);
        // its two seconds were over while it waited: it leaves now
        QTRY_COMPARE_WITH_TIMEOUT(tr.uploads().size(), 0, 1500);
        // and a row that goes on is the row of its user again afterwards
        session(p, QStringLiteral("s3"), QStringLiteral("user_a"), 'A', 9000, 10);
        QCOMPARE(tr.uploads().first().id, QStringLiteral("up:ed2k:s3"));
    }

    // "Clear complete uploads after" and Clear Complete do not take a row that is queued or uploading again
    void clockLeavesARowThatGoesOn()
    {
        SimpleSettings s;
        s.setValue(keys::transfers::AutoClearUploads, true);
        s.setValue(keys::transfers::ClearCompleteUploadsSec, 1);
        UploadTracker tr(&s);
        FakePlugin p(Net::ED2K, NetworkPlugin::CanServe);
        tr.attach(&p);
        session(p, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 9000, 500);
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 9000, 0, TransferState::Queued));   // eD2k: at once
        QTest::qWait(1600);
        QCOMPARE(tr.uploads().size(), 1);
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 9000, 40, TransferState::Transferring));
        tr.clearFinished();
        QTest::qWait(1200);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().done, qint64(540));
        p.emitUploadFinished(QStringLiteral("s2"));
        QCOMPARE(tr.uploads().size(), 1);   // ended now: a second from here
        QTest::qWait(300);
        QCOMPARE(tr.uploads().size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(tr.uploads().size(), 0, 3000);
    }

    // the statistics, the log line and the per-file count are per session as before: nothing twice, nothing lost;
    // "Complete" is said of one session that sent the whole file, never of a sum
    void countsStayPerSession()
    {
        QTemporaryDir dir;
        Database db;
        QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
        static QStringList lines;
        lines.clear();
        const QtMessageHandler prev = qInstallMessageHandler([](QtMsgType, const QMessageLogContext &, const QString &m) { lines << m; });
        qint64 said = 0;
        {
            UploadTracker tr(&settings);
            tr.setDatabase(&db);
            FakePlugin p(Net::ED2K, NetworkPlugin::CanServe);
            tr.attach(&p);
            connect(&tr, &UploadTracker::bytesSent, &tr, [&said](const FileHashes &, qint64 n) { said += n; });
            session(p, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 1000, 400);
            session(p, QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 1000, 300);
            p.emitUpload(up(QStringLiteral("q"), QStringLiteral("user_a"), 'A', 1000, 0, TransferState::Queued));   // waited only
            p.emitUploadFinished(QStringLiteral("q"));
            session(p, QStringLiteral("s3"), QStringLiteral("user_a"), 'A', 1000, 300);
            QCOMPARE(tr.uploads().size(), 1);
            QCOMPARE(tr.uploads().first().done, qint64(1000));
            // the sum reached the size: three sessions do not say that the user has every byte
            QCOMPARE(tr.uploads().first().statusText, QStringLiteral("Finished"));
            session(p, QStringLiteral("s4"), QStringLiteral("user_a"), 'A', 1000, 150);   // over the size: the true figure
            QCOMPARE(tr.uploads().first().done, qint64(1150));
            QCOMPARE(tr.uploads().first().size, qint64(1000));
            QCOMPARE(tr.uploads().first().statusText, QStringLiteral("Finished"));
            const auto t = tr.uploadTotals().value(Net::ED2K);
            QCOMPARE(t.bytes, qint64(1150));
            QCOMPARE(t.bytesThisRun, qint64(1150));
            QCOMPARE(t.sessions, qint64(4));
            QCOMPARE(said, qint64(1150));
            // one session sends it all, in the row that went on: "Complete"
            session(p, QStringLiteral("s5"), QStringLiteral("user_a"), 'A', 1000, 1000);
            QCOMPARE(tr.uploads().size(), 1);
            QCOMPARE(tr.uploads().first().statusText, QStringLiteral("Complete"));
            QCOMPARE(tr.uploads().first().done, qint64(2150));
            QCOMPARE(tr.uploadTotals().value(Net::ED2K).bytes, qint64(2150));
            QCOMPARE(tr.uploadTotals().value(Net::ED2K).sessions, qint64(5));
        }
        qInstallMessageHandler(prev);
        const QString all = lines.join(QLatin1Char('\n'));
        QCOMPARE(all.count(QStringLiteral("upload ended:")), 5);
        QVERIFY2(all.contains(QStringLiteral("upload ended: ed2k 400 bytes in")), qPrintable(all));
        QCOMPARE(all.count(QStringLiteral("upload ended: ed2k 300 bytes in")), 2);
        QVERIFY2(all.contains(QStringLiteral("upload ended: ed2k 150 bytes in")), qPrintable(all));
        QVERIFY2(!all.contains(QStringLiteral(" 700 bytes")) && !all.contains(QStringLiteral(" 1150 bytes")), qPrintable(all));
        QCOMPARE(all.count(QStringLiteral("whole file")), 1);
        QVERIFY2(all.contains(QStringLiteral("upload ended: ed2k 1000 bytes in")), qPrintable(all));
        db.flush();
        UploadTracker again(&settings);
        again.setDatabase(&db);
        QCOMPARE(again.uploadTotals().value(Net::ED2K).bytes, qint64(2150));
        QCOMPARE(again.uploadTotals().value(Net::ED2K).sessions, qint64(5));
    }

    // the shared file's own count (Shared Files: uploaded, requests): each session's bytes once, a request per session
    void fileCountsPerSession()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath(QStringLiteral("share"))));
        {
            QFile f(dir.filePath(QStringLiteral("share/Sample Show A.avi")));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(5000, 'a'));
        }
        SimpleSettings s;
        s.setValue(keys::library::WatchFolders, false);
        Database db;
        QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
        Library lib(&s, &db);
        lib.addFolder(dir.filePath(QStringLiteral("share")), true);
        lib.start();
        QVERIFY(lib.waitIdle(30000));
        QCOMPARE(lib.sharedFiles().size(), 1);
        const SharedFile file = lib.sharedFiles().first();
        QVERIFY(file.hashed);
        UploadTracker tr(&settings);
        tr.setLibrary(&lib);
        FakePlugin p(Net::ED2K, NetworkPlugin::CanServe);
        tr.attach(&p);
        auto one = [&](const QString &id, qint64 sent) {
            TransferInfo t = up(id, QStringLiteral("user_a"), 'A', file.size, sent, TransferState::Transferring);
            t.hashes = file.hashes;
            p.emitUpload(t);
            p.emitUploadFinished(id);
        };
        one(QStringLiteral("s1"), 400);
        one(QStringLiteral("s2"), 300);
        one(QStringLiteral("s3"), 200);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().done, qint64(900));
        const SharedFile now = lib.sharedFiles().first();
        QCOMPARE(now.uploadedBytes, file.uploadedBytes + 900);
        QCOMPARE(now.requests, file.requests + 3);
        lib.stop();
    }

    // Cancel, Start Transfer and the priority act on the session the row shows now; an ended row has nothing to stop
    void actionsReachTheCurrentSession()
    {
        UploadTracker tr(&settings);
        QueuePlugin p(Net::ED2K, NetworkPlugin::CanServe);
        tr.attach(&p);
        session(p, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 9000, 500);
        const QString row = tr.uploads().first().id;
        QVERIFY(!tr.startNow(row));   // between sessions
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 9000, 0, TransferState::Queued));
        QVERIFY(tr.startNow(row));
        QCOMPARE(p.startedUploads, QStringList{QStringLiteral("s2")});
        QVERIFY(tr.setPriority(row, 1));
        QCOMPARE(p.priorities.value(QStringLiteral("s2")), 1);
        QCOMPARE(tr.uploads().first().priority, 1);
        tr.cancelUpload(row);
        QCOMPARE(p.cancelledUploads, QStringList{QStringLiteral("s2")});
        QCOMPARE(tr.uploads().size(), 0);
        // an ended row: removed, nothing asked of the network
        session(p, QStringLiteral("s3"), QStringLiteral("user_a"), 'A', 9000, 500);
        session(p, QStringLiteral("s4"), QStringLiteral("user_a"), 'A', 9000, 500);
        tr.cancelUpload(tr.uploads().first().id);
        QCOMPARE(p.cancelledUploads, QStringList{QStringLiteral("s2")});
        QCOMPARE(tr.uploads().size(), 0);
    }

    // Cancel takes the row away, also when the network has the next upload of that user before the call is back: that
    // one is a new row from zero (it does not go on in the row that leaves, and it is not left without a row)
    void cancelWhileTheNextBegins()
    {
        UploadTracker tr(&settings);
        AtOncePlugin p(Net::ED2K, NetworkPlugin::CanServe);
        tr.attach(&p);
        Seen seen(tr);
        p.onCancel = [&](const QString &id) {
            p.emitUploadFinished(id);
            p.emitUpload(up(QStringLiteral("s3"), QStringLiteral("user_a"), 'A', 9000, 0, TransferState::Queued));
        };
        session(p, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 9000, 500);
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 9000, 300, TransferState::Transferring));
        const QString row = tr.uploads().first().id;
        tr.cancelUpload(row);
        QCOMPARE(p.cancelledUploads, QStringList{QStringLiteral("s2")});
        QCOMPARE(seen.removed.size(), 1);
        QCOMPARE(seen.removed.first().first().toString(), row);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().id, QStringLiteral("up:ed2k:s3"));
        QCOMPARE(tr.uploads().first().done, qint64(0));
        QCOMPARE(tr.uploads().first().state, TransferState::Queued);
        QCOMPARE(tr.activeCount(), 1);
        // what the stopped session had sent is counted as before
        QCOMPARE(tr.uploadTotals().value(Net::ED2K).bytesThisRun, qint64(800));
        QCOMPARE(tr.uploadTotals().value(Net::ED2K).sessionsThisRun, qint64(2));
        // and that row lives on as any other
        p.onCancel = nullptr;
        p.emitUpload(up(QStringLiteral("s3"), QStringLiteral("user_a"), 'A', 9000, 40, TransferState::Transferring));
        p.emitUploadFinished(QStringLiteral("s3"));
        session(p, QStringLiteral("s4"), QStringLiteral("user_a"), 'A', 9000, 60);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().id, QStringLiteral("up:ed2k:s3"));
        QCOMPARE(tr.uploads().first().done, qint64(100));
    }

    // a late word of a session that ended changes nothing in the row that went on, and makes no row
    void lateWordOfAnEndedSession()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::ED2K, NetworkPlugin::CanServe);
        tr.attach(&p);
        Seen seen(tr);
        session(p, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 9000, 500);
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 9000, 100, TransferState::Transferring));
        const TransferInfo row = tr.uploads().first();
        p.emitUpload(up(QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 9000, 500, TransferState::Completed, QStringLiteral("Finished")));
        p.emitUploadFinished(QStringLiteral("s1"));
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().state, TransferState::Transferring);
        QCOMPARE(tr.uploads().first().done, qint64(600));
        QCOMPARE(seen.added.size(), 1);
        p.emitUploadFinished(QStringLiteral("s2"));
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 9000, 100, TransferState::Transferring));
        p.emitUploadFinished(QStringLiteral("s2"));
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(tr.uploads().first().done, qint64(600));
        QCOMPARE(tr.uploads().first().statusText, QStringLiteral("Finished"));
        QCOMPARE(tr.uploadTotals().value(Net::ED2K).sessions, qint64(2));
    }

    // who the user is: the plugin's id of it; none known: a row per upload as before. Which file: a hash, or with no
    // hash at all the same path; neither: a row per upload
    void whoAndWhatIsNotKnown()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::Soulseek, NetworkPlugin::CanServe);
        tr.attach(&p);
        session(p, QStringLiteral("n1"), QString(), 'A', 9000, 500);
        session(p, QStringLiteral("n2"), QString(), 'A', 9000, 500);
        QCOMPARE(tr.uploads().size(), 2);
        auto bare = [](const QString &id, const QString &path, qint64 done, bool ended) {
            TransferInfo t = up(id, QStringLiteral("user_a"), 'A', 9000, done, ended ? TransferState::Completed : TransferState::Transferring);
            t.hashes = FileHashes();
            t.savePath = path;
            return t;
        };
        for (const QString &id : {QStringLiteral("h1"), QStringLiteral("h2")}) {   // no hash, no path
            p.emitUpload(bare(id, QString(), 100, false));
            p.emitUploadFinished(id);
        }
        QCOMPARE(tr.uploads().size(), 4);
        for (const QString &id : {QStringLiteral("p1"), QStringLiteral("p2"), QStringLiteral("p3")}) {   // no hash, its path
            p.emitUpload(bare(id, id == QLatin1String("p3") ? QStringLiteral("/share/b/Sample Show A.avi") : QStringLiteral("/share/a/Sample Show A.avi"), 100, false));
            p.emitUploadFinished(id);
        }
        QCOMPARE(tr.uploads().size(), 6);
        QCOMPARE(end(tr, QStringLiteral(":p1")).done, qint64(200));
        QCOMPARE(end(tr, QStringLiteral(":p3")).done, qint64(100));
        // a file known by one hash here and by two there is the same file; by different hashes of one kind it is not
        TransferInfo a = up(QStringLiteral("m1"), QStringLiteral("user_m"), 'M', 9000, 100, TransferState::Transferring);
        p.emitUpload(a);
        p.emitUploadFinished(QStringLiteral("m1"));
        TransferInfo b = up(QStringLiteral("m2"), QStringLiteral("user_m"), 'M', 9000, 100, TransferState::Transferring);
        b.hashes.blake3 = QByteArray(32, 'x');   // the library learned one more hash of it meanwhile
        p.emitUpload(b);
        p.emitUploadFinished(QStringLiteral("m2"));
        QCOMPARE(end(tr, QStringLiteral(":m1")).done, qint64(200));
        QCOMPARE(tr.uploads().size(), 7);
    }

    // Gnutella: every connection of a downloader has another port, so its peer id is new each time; the plugin names
    // the user for this rule (TransferInfo::uploadUser), and no row carries that on
    void gnutellaConnectionsOfOneAddress()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::Gnutella, NetworkPlugin::CanServe);
        tr.attach(&p);
        Seen seen(tr);
        auto conn = [&](const QString &id, const QString &host, int port, qint64 sent) {
            TransferInfo t = up(id, QStringLiteral("%1:%2").arg(host).arg(port), 'A', 9000, sent, TransferState::Transferring);
            t.peer.name = host;
            t.peer.address = t.peer.id;
            t.uploadUser = host;
            p.emitUpload(t);
            p.emitUploadFinished(id);
        };
        conn(QStringLiteral("g1"), QStringLiteral("192.0.2.9"), 50001, 100);
        conn(QStringLiteral("g2"), QStringLiteral("192.0.2.9"), 50002, 100);
        conn(QStringLiteral("g3"), QStringLiteral("192.0.2.10"), 50001, 100);   // another address
        QCOMPARE(tr.uploads().size(), 2);
        QCOMPARE(end(tr, QStringLiteral(":g1")).done, qint64(200));
        QCOMPARE(end(tr, QStringLiteral(":g1")).peer.id, QStringLiteral("192.0.2.9:50002"));   // of the connection it shows
        for (const TransferInfo &t : tr.uploads()) QVERIFY(t.uploadUser.isEmpty());
        for (const QList<QVariant> &c : seen.added) QVERIFY(c.first().value<TransferInfo>().uploadUser.isEmpty());
        for (const QList<QVariant> &c : seen.changed) QVERIFY(c.first().value<TransferInfo>().uploadUser.isEmpty());
        TransferInfo got;
        QVERIFY(tr.upload(end(tr, QStringLiteral(":g1")).id, &got));
        QVERIFY(got.uploadUser.isEmpty());
        // without the plugin's word the two connections are two users
        TransferInfo t = up(QStringLiteral("g4"), QStringLiteral("192.0.2.11:50001"), 'A', 9000, 100, TransferState::Transferring);
        p.emitUpload(t);
        p.emitUploadFinished(QStringLiteral("g4"));
        t = up(QStringLiteral("g5"), QStringLiteral("192.0.2.11:50002"), 'A', 9000, 100, TransferState::Transferring);
        p.emitUpload(t);
        p.emitUploadFinished(QStringLiteral("g5"));
        QCOMPARE(tr.uploads().size(), 4);
    }

    // TransferInfo::uploadUser is an address without its port: it goes from a plugin to the tracker and nowhere else
    // (not to a row, the interface, the local API, the log or a stored file). In the program's source only the type,
    // the tracker and the Gnutella plugin name it
    void uploadUserIsNamedNowhereElse()
    {
        const QDir src(QStringLiteral(MX_SOURCE_DIR "/src"));
        if (!src.exists(QStringLiteral("core/upload_tracker.cpp"))) QSKIP("the source tree is not here");
        const QSet<QString> allowed{QStringLiteral("api/mx/types.h"), QStringLiteral("core/upload_tracker.h"),
                                    QStringLiteral("core/upload_tracker.cpp"), QStringLiteral("net/gnutella/gnut_upload.cpp")};
        QStringList named;
        int read = 0;
        QDirIterator it(src.path(), {QStringLiteral("*.cpp"), QStringLiteral("*.h"), QStringLiteral("*.mm")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            QFile f(it.next());
            QVERIFY(f.open(QIODevice::ReadOnly));
            ++read;
            if (f.readAll().contains("uploadUser")) named << src.relativeFilePath(f.fileName());
        }
        QVERIFY(read > 500);
        named.sort();
        for (const QString &n : std::as_const(named)) QVERIFY2(allowed.contains(n), qPrintable(n));
        QCOMPARE(named.size(), int(allowed.size()));
    }

    // only an ended row is taken over: two uploads of one user on one file at the same time keep a row each, and the
    // next one goes on in the one that ended (the last to end when both did)
    void uploadsAtTheSameTimeKeepTheirRows()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::Gnutella, NetworkPlugin::CanServe);
        tr.attach(&p);
        p.emitUpload(up(QStringLiteral("a"), QStringLiteral("user_a"), 'A', 9000, 100, TransferState::Transferring));
        p.emitUpload(up(QStringLiteral("b"), QStringLiteral("user_a"), 'A', 9000, 200, TransferState::Transferring));
        QCOMPARE(tr.uploads().size(), 2);
        p.emitUploadFinished(QStringLiteral("a"));
        p.emitUpload(up(QStringLiteral("c"), QStringLiteral("user_a"), 'A', 9000, 10, TransferState::Transferring));
        QCOMPARE(tr.uploads().size(), 2);
        QCOMPARE(end(tr, QStringLiteral(":a")).done, qint64(110));
        QCOMPARE(end(tr, QStringLiteral(":b")).done, qint64(200));
        p.emitUploadFinished(QStringLiteral("c"));
        QTest::qWait(5);
        p.emitUploadFinished(QStringLiteral("b"));   // the last to end
        p.emitUpload(up(QStringLiteral("d"), QStringLiteral("user_a"), 'A', 9000, 1, TransferState::Transferring));
        QCOMPARE(tr.uploads().size(), 2);
        QCOMPARE(end(tr, QStringLiteral(":a")).done, qint64(110));
        QCOMPARE(end(tr, QStringLiteral(":b")).done, qint64(201));
    }

    // BitTorrent, as its worker reports (a peer's row ends when it is idle and is born again under a new id, the
    // torrent by its info hash, the peer by its address): one row; its bytes are not in the network's total (they
    // come from the torrents' own count), its uploads are
    void bitTorrentPeerComesBack()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::BitTorrent, NetworkPlugin::CanServe);
        tr.attach(&p);
        auto peerRow = [](int serial, const QString &addr, qint64 done, TransferState st, const QString &text) {
            TransferInfo t;
            t.id = QStringLiteral("bt:t1/%1:%2").arg(serial).arg(addr);
            t.name = QStringLiteral("Sample Show Season 1");
            t.size = 4000000;
            t.isBundle = true;
            t.done = done;
            t.state = st;
            t.statusText = mx::ShownText::untyped(text);
            t.hashes.btih = QByteArray(20, 't');
            t.peer.net = Net::BitTorrent;
            t.peer.id = addr;
            t.peer.name = addr;
            return t;
        };
        const QString a = QStringLiteral("198.51.100.7:6881"), b = QStringLiteral("198.51.100.8:6881");
        p.emitUpload(peerRow(1, a, 300000, TransferState::Transferring, QStringLiteral("Uploading")));
        p.emitUpload(peerRow(1, a, 300000, TransferState::Cancelled, QStringLiteral("Stopped (Idle)")));
        p.emitUploadFinished(peerRow(1, a, 0, TransferState::Cancelled, QString()).id);
        p.emitUpload(peerRow(2, b, 50000, TransferState::Transferring, QStringLiteral("Uploading")));
        QCOMPARE(tr.uploads().size(), 2);
        p.emitUpload(peerRow(3, a, 16384, TransferState::Transferring, QStringLiteral("Uploading")));
        QCOMPARE(tr.uploads().size(), 2);
        TransferInfo row = end(tr, QStringLiteral("/1:") + a);
        QCOMPARE(row.done, qint64(316384));
        QCOMPARE(row.statusText, QStringLiteral("Uploading"));
        p.emitUpload(peerRow(3, a, 200000, TransferState::Cancelled, QStringLiteral("Disconnected")));
        p.emitUploadFinished(peerRow(3, a, 0, TransferState::Cancelled, QString()).id);
        row = end(tr, QStringLiteral("/1:") + a);
        QCOMPARE(row.done, qint64(500000));
        QCOMPARE(row.statusText, QStringLiteral("Disconnected"));
        QCOMPARE(row.state, TransferState::Cancelled);
        QCOMPARE(tr.uploadTotals().value(Net::BitTorrent).bytes, qint64(0));
        QCOMPARE(tr.uploadTotals().value(Net::BitTorrent).sessions, qint64(2));
    }

    // a waiting eD2k client that asks for another file keeps its queue place and its id: the row of the first file
    // stays as it had ended, the other file gets a row of its own from zero
    void sessionGoesOnToAnotherFile()
    {
        UploadTracker tr(&settings);
        FakePlugin p(Net::ED2K, NetworkPlugin::CanServe);
        tr.attach(&p);
        Seen seen(tr);
        session(p, QStringLiteral("s1"), QStringLiteral("user_a"), 'A', 9000, 500);
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'A', 9000, 0, TransferState::Queued));
        QCOMPARE(tr.uploads().size(), 1);
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'B', 7000, 0, TransferState::Queued));
        QCOMPARE(tr.uploads().size(), 2);
        QCOMPARE(seen.added.size(), 2);
        TransferInfo a = end(tr, QStringLiteral(":s1")), b = end(tr, QStringLiteral(":s2"));
        QCOMPARE(a.name, QStringLiteral("Sample Show A.avi"));
        QCOMPARE(a.statusText, QStringLiteral("Finished"));
        QCOMPARE(a.done, qint64(500));
        QCOMPARE(b.name, QStringLiteral("Sample Show B.avi"));
        QCOMPARE(b.state, TransferState::Queued);
        QCOMPARE(b.done, qint64(0));
        p.emitUpload(up(QStringLiteral("s2"), QStringLiteral("user_a"), 'B', 7000, 70, TransferState::Transferring));
        p.emitUploadFinished(QStringLiteral("s2"));
        QCOMPARE(end(tr, QStringLiteral(":s2")).done, qint64(70));
        QCOMPARE(end(tr, QStringLiteral(":s1")).done, qint64(500));
        tr.cancelUpload(b.id);
        QCOMPARE(p.cancelledUploads, QStringList());   // ended
        // and file A's row goes on with A's next session
        session(p, QStringLiteral("s3"), QStringLiteral("user_a"), 'A', 9000, 5);
        QCOMPARE(tr.uploads().size(), 1);
        QCOMPARE(end(tr, QStringLiteral(":s1")).done, qint64(505));
    }
};

QTEST_MAIN(TstUploadRows)
#include "tst_upload_rows.moc"
