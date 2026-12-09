// SPDX-License-Identifier: GPL-3.0-or-later
// [iss-1] The memory of the BitTorrent upload rows (src/net/bt/bt_up_memory.h) stays bounded on a seeder that
// meets new peers for weeks, and never gives a new row the id of an earlier one (the core keeps ended rows and
// ignores reports for their ids), also for a peer whose memory was dropped.
#include <QtCore/QSet>
#include <QtTest/QtTest>

#include "bt_up_memory.h"

using mx::bt::UpMemory;

namespace {
QString key(int torrent, int peer)
{
    return QStringLiteral("bt:%1:10.%2.%3.%4:6881")
        .arg(QString::number(torrent).repeated(40).left(40))
        .arg((peer >> 16) & 255)
        .arg((peer >> 8) & 255)
        .arg(peer & 255);
}
} // namespace

class TstIss1UpMemory : public QObject {
    Q_OBJECT
private slots:
    // many ended rows: the memory stays at its cap, the oldest ended go first; ids never repeat
    void boundedAndUnique()
    {
        UpMemory m(64);
        QSet<QString> ids;
        for (int p = 0; p < 20000; ++p) {
            const QString id = m.newId(key(1, p));
            QVERIFY2(!ids.contains(id), qPrintable(id));
            ids.insert(id);
            QCOMPARE(id.section(QLatin1Char(':'), 2), key(1, p).section(QLatin1Char(':'), 2));   // cancelUpload finds the endpoint
            m.ended(key(1, p), 100000 + p);
            QVERIFY(m.size() <= 64);
        }
        QCOMPARE(m.size(), std::size_t(64));
        QVERIFY(m.remembers(key(1, 19999)) && m.remembers(key(1, 19936)) && !m.remembers(key(1, 19935)));
        // a peer whose memory was dropped comes back: a running row with an id not used before, and no correction
        const QString again = m.newId(key(1, 0));
        QVERIFY(!ids.contains(again));
        QCOMPARE(m.takeBase(key(1, 0), 100000 + 5000), qint64(0));
        // a remembered one: only what follows (libtorrent goes on from the last count, in whole KiB)
        QCOMPARE(m.takeBase(key(1, 19999), 119999 + 700), qint64(-119999));
        QVERIFY(!m.remembers(key(1, 19999)));   // used up
        m.ended(key(1, 19998), 5000);
        QCOMPARE(m.takeBase(key(1, 19998), 4096 + 10), qint64(-4096));   // restored as 4 KiB, then 10 bytes more
        m.ended(key(1, 19997), 5000);
        QCOMPARE(m.takeBase(key(1, 19997), 30), qint64(0));   // a new counter
    }

    // a removed torrent's keys go; the others stay
    void torrentGone()
    {
        UpMemory m(4096);
        for (int p = 0; p < 300; ++p) {
            m.ended(key(2, p), 1000);
            m.ended(key(3, p), 1000);
        }
        QCOMPARE(m.size(), std::size_t(600));
        m.torrentGone(key(2, 0).section(QLatin1Char(':'), 1, 1));
        QCOMPARE(m.size(), std::size_t(300));
        QVERIFY(!m.remembers(key(2, 7)) && m.remembers(key(3, 7)));
        m.ended(key(4, 1), -1);   // nothing to remember
        QCOMPARE(m.size(), std::size_t(300));
    }
};

QTEST_GUILESS_MAIN(TstIss1UpMemory)
#include "tst_iss1_upmemory.moc"
