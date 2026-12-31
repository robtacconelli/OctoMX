// SPDX-License-Identifier: GPL-3.0-or-later
// [hashkeep-618] core/hash_keep.h: when a hashed file is read again: the pure decisions
#include <QtTest/QtTest>

#include "core/hash_keep.h"

using namespace mx::hashkeep;

namespace {
constexpr qint64 kMin = 60 * 1000;
constexpr qint64 kHour = 60 * kMin;
constexpr qint64 kDay = 24 * kHour;
const qint64 kNow = 1800000000000LL;   // the wall clock of the rows
constexpr qint64 kStill = 2 * kMin;
const qint64 kBase = kNow - 10 * kDay + 1123;   // an odd second and 123 ms

Known known(qint64 size, qint64 mtimeMs)
{
    return Known{size, mtimeMs};
}

// the times of a folder of n files (an odd second and 123 ms, 7 s apart), each made into its new time by `to`
QList<QPair<qint64, qint64>> folder(int n, const std::function<qint64(int, qint64)> &to)
{
    QList<QPair<qint64, qint64>> out;
    for (int i = 0; i < n; ++i) {
        const qint64 t = kBase + i * 7000;
        out << qMakePair(t, to(i, t));
    }
    return out;
}
qint64 down(qint64 t, qint64 unit)
{
    return t - ((t % unit) + unit) % unit;
}
} // namespace

class TestHashKeep : public QObject {
    Q_OBJECT
private slots:
    void verdictRules()
    {
        const qint64 t = kNow - 10 * kDay;
        const Known big = known(25000000, t);
        auto v = [](const Known &k, qint64 size, qint64 mtime) { return verdict(k, {size, mtime}, kNow, kStill); };
        QCOMPARE(v(big, big.size, t), Verdict::Same);
        QCOMPARE(v(big, big.size + 1, t), Verdict::Rehash);
        QCOMPARE(v(big, big.size - 1, t + kHour), Verdict::Rehash);
        QCOMPARE(v(big, big.size, t + 1), Verdict::TimeDiffers);
        QCOMPARE(v(big, big.size, t + kHour), Verdict::TimeDiffers);
        // still changing: a time less than two minutes old, whatever the difference
        QCOMPARE(v(big, big.size, kNow - 30000), Verdict::StillChanging);
        // a time in the future says nothing of a writer (another system's clock)
        QCOMPARE(v(big, big.size, kNow + 5 * kHour), Verdict::TimeDiffers);
    }

    void transforms_data()
    {
        QTest::addColumn<qint64>("from");
        QTest::addColumn<qint64>("to");
        QTest::addColumn<int>("steps");    // of the first transformation found that is a step, or 0
        QTest::addColumn<bool>("any");
        QTest::addRow("+1 h") << kBase << kBase + kHour << 4 << true;
        QTest::addRow("-1 h") << kBase << kBase - kHour << -4 << true;
        QTest::addRow("+5 h 45 min") << kBase << kBase + 5 * kHour + 45 * kMin << 23 << true;
        QTest::addRow("+26 h") << kBase << kBase + 26 * kHour << 104 << true;
        QTest::addRow("+26 h 15 min: no") << kBase << kBase + 26 * kHour + 15 * kMin << 0 << false;
        QTest::addRow("whole second down") << kBase << down(kBase, 1000) << 0 << true;
        QTest::addRow("whole second up") << kBase << down(kBase, 1000) + 1000 << 0 << true;
        QTest::addRow("even second down") << kBase << down(kBase, 2000) << 0 << true;
        QTest::addRow("-1 h and even second") << kBase << down(kBase, 2000) - kHour << -4 << true;
        QTest::addRow("+1 h and 7 ms: no") << kBase << kBase + kHour + 7 << 0 << false;
        QTest::addRow("999 ms off, not a cut: no") << kBase << kBase + 999 << 0 << false;
        QTest::addRow("a cut of a time already whole: no") << down(kBase, 2000) << down(kBase, 2000) - 1000 << 0 << false;
        QTest::addRow("+7 min: no") << kBase << kBase + 7 * kMin << 0 << false;
        QTest::addRow("the same: none") << kBase << kBase << 0 << false;
    }
    void transforms()
    {
        QFETCH(qint64, from);
        QFETCH(qint64, to);
        QFETCH(int, steps);
        QFETCH(bool, any);
        const QList<Transform> t = transformsOf(from, to);
        QCOMPARE(!t.isEmpty(), any);
        for (const Transform &x : t) QCOMPARE(x.apply(from), to);
        if (steps != 0) QCOMPARE(t.first().steps, steps);
        // negative times (before 1970) cut the same way
        QCOMPARE((Transform{0, 2000, false}).apply(-1), qint64(-2000));
        QCOMPARE((Transform{0, 1000, true}).apply(-1500), qint64(-1000));
    }

    // rule 3: a transformation is the system's only when the whole folder moved that way
    void quorum_data()
    {
        QTest::addColumn<int>("files");
        QTest::addColumn<int>("how");
        QTest::addColumn<bool>("adopted");
        QTest::addColumn<int>("showed");
        QTest::addColumn<int>("kept");
        QTest::addColumn<int>("others");
        // how: 0 every file +1 h; 1 two of six +24 h, the rest kept; 2 three of six +1 h, the rest kept; 3 every file
        // whole seconds down; 4 every file even seconds down, -1 h; 5 every file +1 h but one rewritten at another time;
        // 6 one file whole seconds down, the rest kept; 7 every file whole seconds down but one kept its ms;
        // 8 forty files +1 h, two at other times; 9 forty files +1 h, three at other times; 10 three files +1 h, alone
        // in their folder; 11 every file rounded up to the second; 12 every file +1 h but one kept its time
        QTest::addRow("whole folder +1 h") << 6 << 0 << true << 6 << 0 << 0;
        QTest::addRow("two of six +24 h (REV2)") << 6 << 1 << false << 2 << 4 << 0;
        QTest::addRow("three of six +1 h, three kept") << 6 << 2 << false << 3 << 3 << 0;
        QTest::addRow("whole folder cut to seconds") << 6 << 3 << true << 6 << 0 << 0;
        QTest::addRow("whole folder FAT, -1 h") << 6 << 4 << true << 6 << 0 << 0;
        QTest::addRow("+1 h with one real change (17 %%)") << 6 << 5 << false << 5 << 0 << 1;
        QTest::addRow("one file to the second (REV3)") << 6 << 6 << false << 1 << 5 << 0;
        QTest::addRow("cut but one kept its ms") << 6 << 7 << false << 5 << 1 << 0;
        QTest::addRow("40 files +1 h, 2 others (5 %%)") << 40 << 8 << true << 38 << 0 << 2;
        QTest::addRow("40 files +1 h, 3 others (7.5 %%)") << 40 << 9 << false << 37 << 0 << 3;
        QTest::addRow("three files +1 h, alone") << 3 << 10 << true << 3 << 0 << 0;
        QTest::addRow("two files +1 h, alone") << 2 << 10 << false << 2 << 0 << 0;
        QTest::addRow("whole folder rounded up") << 6 << 11 << true << 6 << 0 << 0;
        QTest::addRow("+1 h but one kept its time") << 6 << 12 << false << 5 << 1 << 0;
    }
    void quorum()
    {
        QFETCH(int, files);
        QFETCH(int, how);
        QFETCH(bool, adopted);
        QFETCH(int, showed);
        QFETCH(int, kept);
        QFETCH(int, others);
        const auto times = folder(files, [how](int i, qint64 t) -> qint64 {
            switch (how) {
            case 0: case 10: return t + kHour;
            case 1: return i < 2 ? t + kDay : t;
            case 2: return i < 3 ? t + kHour : t;
            case 3: return down(t, 1000);
            case 4: return down(t, 2000) - kHour;
            case 5: return i == 0 ? t + 3 * kHour + 7 * kMin : t + kHour;
            case 6: return i == 0 ? down(t, 1000) : t;
            case 7: return i == 0 ? t : down(t, 1000);
            case 8: return i < 2 ? t + 3 * kHour + 7 * kMin + i : t + kHour;
            case 9: return i < 3 ? t + 3 * kHour + 7 * kMin + i : t + kHour;
            case 11: return down(t, 1000) + 1000;
            case 12: return i == 0 ? t : t + kHour;
            }
            return t;
        });
        const Quorum q = settleFolder(times);
        QCOMPARE(q.files, files);
        QCOMPARE(q.adopted, adopted);
        QCOMPARE(q.showed, showed);
        QCOMPARE(q.kept, kept);
        QCOMPARE(q.others, others);
        if (adopted) QCOMPARE(q.why(), (how == 0 || how == 4 || (how >= 8 && how <= 10)) ? Why::Shift : Why::Cut);
        QVERIFY(!quorumLine(q).isEmpty());
    }

    // a cut: a file that kept its time and is on the unit is consistent with it (FAT: a file written on an even second)
    void quorumCutKeepsWholeTimes()
    {
        QList<QPair<qint64, qint64>> times;
        for (int i = 0; i < 4; ++i) times << qMakePair(kBase + i * 7000, down(kBase + i * 7000, 1000));
        const qint64 whole = down(kBase, 1000) + 60000;
        times << qMakePair(whole, whole);
        Quorum q = settleFolder(times);
        QVERIFY(q.adopted);
        QCOMPARE(q.kept, 1);
        times << qMakePair(kBase + 90000, kBase + 90000);   // one with its ms: the cut is not the folder's
        q = settleFolder(times);
        QVERIFY(!q.adopted);
        QCOMPARE(settleFolder({}).files, 0);
    }

    void moves()
    {
        const qint64 t = kNow - 10 * kDay;
        const QStringList roots{QStringLiteral("/new/Videos"), QStringLiteral("/old/Videos")};
        auto goneAll = [](const QString &) { return true; };
        auto noSame = [](const QString &, const QString &) { return false; };
        {   // a folder re-added at another root: same names, sizes and times
            const QList<Vanished> v{{QStringLiteral("/old/Videos/a/Show 01.mkv"), known(1000, t)},
                                    {QStringLiteral("/old/Videos/b/Show 01.mkv"), known(1000, t)},
                                    {QStringLiteral("/old/Videos/Film.mkv"), known(2000, t + 5)}};
            const QList<Arrived> a{{QStringLiteral("/new/Videos/b/Show 01.mkv"), QStringLiteral("/new/Videos"), 1000, t},
                                   {QStringLiteral("/new/Videos/a/Show 01.mkv"), QStringLiteral("/new/Videos"), 1000, t},
                                   {QStringLiteral("/new/Videos/Film.mkv"), QStringLiteral("/new/Videos"), 2000, t + 5}};
            const QList<Moved> m = matchMoved(a, v, roots, kNow, kStill, goneAll, noSame);
            QCOMPARE(m.at(0).vanished, 1);   // the same relative path wins
            QCOMPARE(m.at(1).vanished, 0);
            QCOMPARE(m.at(2).vanished, 2);
            for (const Moved &x : m) QVERIFY(x.exact);
        }
        {   // a record whose file is still there is not taken (two files), unless it is the same file with the same time
            const QList<Vanished> v{{QStringLiteral("/old/Videos/Film.mkv"), known(2000, t)}};
            const QList<Arrived> a{{QStringLiteral("/new/Videos/Film.mkv"), QStringLiteral("/new/Videos"), 2000, t}};
            auto there = [](const QString &) { return false; };
            QCOMPARE(matchMoved(a, v, roots, kNow, kStill, there, noSame).at(0).vanished, -1);
            auto same = [](const QString &, const QString &) { return true; };
            QCOMPARE(matchMoved(a, v, roots, kNow, kStill, there, same).at(0).vanished, 0);
            // the same identity with another time: not taken (an inode number is used again after a delete)
            const QList<Arrived> later{{QStringLiteral("/new/Videos/Film.mkv"), QStringLiteral("/new/Videos"), 2000, t + 1000}};
            QCOMPARE(matchMoved(later, v, roots, kNow, kStill, there, same).at(0).vanished, -1);
        }
        {   // renamed: another name, the same size and exact time, one on each side; two such: none
            const QList<Vanished> v{{QStringLiteral("/old/Videos/Film.mkv"), known(2000, t)}};
            const QList<Arrived> a{{QStringLiteral("/old/Videos/The Film.mkv"), QStringLiteral("/old/Videos"), 2000, t}};
            QCOMPARE(matchMoved(a, v, roots, kNow, kStill, goneAll, noSame).at(0).vanished, 0);
            const QList<Arrived> two{a.first(), {QStringLiteral("/old/Videos/Other.mkv"), QStringLiteral("/old/Videos"), 2000, t}};
            const QList<Moved> m = matchMoved(two, v, roots, kNow, kStill, goneAll, noSame);
            QCOMPARE(m.at(0).vanished, -1);
            QCOMPARE(m.at(1).vanished, -1);
            const QList<Arrived> late{{QStringLiteral("/old/Videos/The Film.mkv"), QStringLiteral("/old/Videos"), 2000, t + 1}};
            QCOMPARE(matchMoved(late, v, roots, kNow, kStill, goneAll, noSame).at(0).vanished, -1);
        }
        {   // the same name and size, another time: a candidate only (its folder's quorum decides); another name: none
            const QList<Vanished> v{{QStringLiteral("/old/Videos/Film.mkv"), known(45000000, t)},
                                    {QStringLiteral("/old/Videos/Song.ogg"), known(3000, t)}};
            const QList<Arrived> a{{QStringLiteral("/new/Videos/Film.mkv"), QStringLiteral("/new/Videos"), 45000000, t + kHour},
                                   {QStringLiteral("/new/Videos/Grain.ogg"), QStringLiteral("/new/Videos"), 3000, t + 1}};
            const QList<Moved> m = matchMoved(a, v, roots, kNow, kStill, goneAll, noSame);
            QCOMPARE(m.at(0).vanished, 0);
            QVERIFY(!m.at(0).exact);
            QCOMPARE(m.at(1).vanished, -1);
        }
        {   // a file with the exact time is served before one with another time
            const QList<Vanished> v{{QStringLiteral("/old/Videos/Film.mkv"), known(2000, t)}};
            const QList<Arrived> a{{QStringLiteral("/new/Videos/Film.mkv"), QStringLiteral("/new/Videos"), 2000, t + kHour},
                                   {QStringLiteral("/new/Videos/x/Film.mkv"), QStringLiteral("/new/Videos"), 2000, t}};
            const QList<Moved> m = matchMoved(a, v, roots, kNow, kStill, goneAll, noSame);
            QCOMPARE(m.at(0).vanished, -1);
            QCOMPARE(m.at(1).vanished, 0);
        }
        {   // two records that fit as well: neither (which one is not known)
            const QList<Vanished> v{{QStringLiteral("/old/Videos/a/Film.mkv"), known(2000, t)},
                                    {QStringLiteral("/old/Videos/b/Film.mkv"), known(2000, t)}};
            const QList<Arrived> a{{QStringLiteral("/new/Videos/c/Film.mkv"), QStringLiteral("/new/Videos"), 2000, t}};
            QCOMPARE(matchMoved(a, v, roots, kNow, kStill, goneAll, noSame).at(0).vanished, -1);
        }
        {   // a file still being written is not matched
            const QList<Vanished> v{{QStringLiteral("/old/Videos/Film.mkv"), known(2000, t)}};
            const QList<Arrived> a{{QStringLiteral("/new/Videos/Film.mkv"), QStringLiteral("/new/Videos"), 2000, kNow - 1000}};
            QCOMPARE(matchMoved(a, v, roots, kNow, kStill, goneAll, noSame).at(0).vanished, -1);
        }
        {   // one record serves one file
            const QList<Vanished> v{{QStringLiteral("/old/Videos/Film.mkv"), known(2000, t)}};
            const QList<Arrived> a{{QStringLiteral("/new/Videos/Film.mkv"), QStringLiteral("/new/Videos"), 2000, t},
                                   {QStringLiteral("/new/Videos/x/Film.mkv"), QStringLiteral("/new/Videos"), 2000, t}};
            const QList<Moved> m = matchMoved(a, v, roots, kNow, kStill, goneAll, noSame);
            QCOMPARE(m.at(0).vanished, 0);
            QCOMPARE(m.at(1).vanished, -1);
        }
    }

    // REV9 (the review of round 2): a FAT time is local time L, read as UTC = L - the offset of the moment: summer time
    // (3600 -> 7200) moves it back one hour. The step taken is that one, never the opposite
    void offsetSignOfFat()
    {
        const qint64 stampLocalMs = 1800000000000LL;
        auto utcOf = [&](int offsetS) { return stampLocalMs - qint64(offsetS) * 1000; };
        const int before = 3600, after = 7200;   // summer time
        const qint64 diff = utcOf(after) - utcOf(before);
        QCOMPARE(diff, qint64(-3600000));
        const int steps = int(diff / kStepMs);
        QVERIFY(offsetExplains(steps, after, before));
        QVERIFY(!offsetExplains(-steps, after, before));
        QVERIFY(offsetExplains(-steps, before, after));   // winter time: forward
        QVERIFY(!offsetExplains(steps, before, before));  // the offset did not change
        QVERIFY(!offsetExplains(steps, after, kNoOffset));
    }

    // round 3: a step only where Windows reads a local FAT volume
    void stepVolumes()
    {
        auto v = [](const char *type, System sys, bool remote = false) {
            Volume x;
            x.type = QString::fromLatin1(type);
            x.system = sys;
            x.remote = remote;
            return x;
        };
        QVERIFY(localTimeVolume(v("FAT32", System::Windows)));
        QVERIFY(localTimeVolume(v("FAT", System::Windows)));
        QVERIFY(localTimeVolume(v("fat16", System::Windows)));
        QVERIFY(!localTimeVolume(v("FAT32", System::Windows, true)));   // a network drive
        QVERIFY(!localTimeVolume(v("exFAT", System::Windows)));         // its times carry their offset
        QVERIFY(!localTimeVolume(v("NTFS", System::Windows)));
        QVERIFY(!localTimeVolume(v("vfat", System::Linux)));            // the kernel's zone
        QVERIFY(!localTimeVolume(v("FAT32", System::Linux)));
        QVERIFY(!localTimeVolume(v("exfat", System::Linux)));
        QVERIFY(!localTimeVolume(v("msdos", System::Mac)));
    }

    // round 4: a volume by its stable identity; the hex in either case is the same volume (a serial noted in upper case
    // meets one in lower case); another kind or an unstable identity: not known
    void volumeByIdentity()
    {
        auto v = [](const char *type, const char *id, bool remote = false) {
            Volume x;
            x.type = QString::fromLatin1(type);
            x.identity = QString::fromLatin1(id);
            x.remote = remote;
            return x;
        };
        QCOMPARE(volumeChange(v("FAT32", "serial:1a2b3c4d"), v("FAT32", "serial:1A2B3C4D")), VolumeChange::Same);
        QCOMPARE(volumeChange(v("vfat", "uuid:1A2B-3C4D"), v("vfat", "uuid:1a2b-3c4d")), VolumeChange::Same);
        QCOMPARE(volumeChange(v("FAT32", "serial:1A2B3C4D"), v("FAT32", "serial:5E6F7A8B")), VolumeChange::Changed);
        QCOMPARE(volumeChange(v("FAT32", "serial:1A2B3C4D"), v("NTFS", "serial:1A2B3C4D")), VolumeChange::Changed);
        QCOMPARE(volumeChange(v("FAT32", "serial:1A2B3C4D"), v("FAT32", "serial:1A2B3C4D", true)), VolumeChange::Changed);
        QCOMPARE(volumeChange(v("FAT32", "guid:\\\\?\\Volume{x}\\"), v("FAT32", "serial:1A2B3C4D")), VolumeChange::Unknown);
        QCOMPARE(volumeChange(v("ext4", "fsid:12"), v("ext4", "fsid:13")), VolumeChange::Unknown);
        // round 5: Linux reads the same drive as "uuid:" in one session and "fsid:" in another (no /dev/disk/by-uuid link
        // yet): not known either way (files read, never a cut)
        QCOMPARE(volumeChange(v("vfat", "uuid:1A2B-3C4D"), v("vfat", "fsid:2049")), VolumeChange::Unknown);
        QCOMPARE(volumeChange(v("vfat", "fsid:2049"), v("vfat", "uuid:1A2B-3C4D")), VolumeChange::Unknown);
        QCOMPARE(volumeChange(v("vfat", "fsid:2049"), v("vfat", "fsid:2049")), VolumeChange::Unknown);
        // Windows: the rule's own serial meets a note of file_fate's GUID kind (a note of a build between): not known
        QCOMPARE(volumeChange(v("FAT32", "guid:\\\\?\\Volume{x}\\"), v("FAT32", "serial:1A2B3C4D")), VolumeChange::Unknown);
        QCOMPARE(volumeChange(v("ext4", "uuid:ab"), v("ext4", "serial:AB")), VolumeChange::Unknown);
        QCOMPARE(volumeChange(Volume(), v("ext4", "uuid:ab")), VolumeChange::Unknown);
    }

    void logLine()
    {
        Counts c;
        QVERIFY(!c.any());
        c.shifted = 3;
        Quorum refused;
        refused.files = 6;
        refused.showed = 2;
        refused.kept = 4;
        c.add(refused);
        QVERIFY(c.any());
        QCOMPARE(c.refused, 1);
        QVERIFY(countsLine(c).contains(QStringLiteral("3 by whole quarter hours")));
        QVERIFY(countsLine(c).contains(QStringLiteral("1 not (2 files showed it, 4 kept their time)")));
        QVERIFY(QString::fromLatin1(whyText(Why::Size)).contains(QStringLiteral("size")));
    }
};

QTEST_MAIN(TestHashKeep)
#include "tst_hash_keep.moc"
