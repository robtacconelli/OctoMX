// SPDX-License-Identifier: GPL-3.0-or-later
// [up0-618] what the system tells of an upload's link for the 10 s upload line of eD2k (mx::linkFigures,
// mx::linkFiguresText in mx/upload_stall.h): the window the downloader advertises, the bytes sent again and the
// retransmission timeouts. The text with all, some and none of the figures (none: the line as before), the counts since
// the line before and on another connection; on a real connected socket the figures the system tells (Linux: all three
// on 6.7 and later; Windows 10 1703 and later: all three; Wine and older Windows: none, quietly), on a socket that is
// not connected none.
#include "mx/upload_stall.h"

#include <QtCore/QRegularExpression>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QtTest>

using namespace mx;

namespace {
LinkFigures figures(qint64 window, qint64 again, qint64 timeouts)
{
    LinkFigures f;
    f.peerWindow = window;
    f.retransmitted = again;
    f.timeouts = timeouts;
    return f;
}
} // namespace

Q_DECLARE_METATYPE(mx::LinkFigures)

class TstLinkFigures : public QObject {
    Q_OBJECT
private slots:
    void text_data()
    {
        QTest::addColumn<LinkFigures>("now");
        QTest::addColumn<LinkFigures>("last");
        QTest::addColumn<QString>("text");
        QTest::newRow("the system tells nothing: the line as before") << LinkFigures() << LinkFigures() << QString();
        QTest::newRow("first line of a connection: all since it began")
            << figures(64 * 1024, 30 * 1024, 3) << LinkFigures()
            << QStringLiteral(", its window 64 KiB, sent again 30 KiB, retransmission timeouts 3");
        QTest::newRow("a window closed, nothing sent again: the client does not read")
            << figures(0, 0, 0) << figures(16 * 1024, 0, 0)
            << QStringLiteral(", its window 0 KiB, sent again 0 KiB, retransmission timeouts 0");
        QTest::newRow("since the line before") << figures(128 * 1024, 50 * 1024, 5) << figures(64 * 1024, 20 * 1024, 2)
                                               << QStringLiteral(", its window 128 KiB, sent again 30 KiB, retransmission timeouts 3");
        QTest::newRow("Linux 5.4 to 6.6: no timeouts") << figures(32 * 1024, 4096, -1) << figures(32 * 1024, 0, -1)
                                                       << QStringLiteral(", its window 32 KiB, sent again 4 KiB");
        QTest::newRow("counts less than before (another connection): all of them")
            << figures(8 * 1024, 2048, 1) << figures(8 * 1024, 900 * 1024, 40) << QStringLiteral(", its window 8 KiB, sent again 2 KiB, retransmission timeouts 1");
    }
    void text()
    {
        QFETCH(LinkFigures, now);
        QFETCH(LinkFigures, last);
        QFETCH(QString, text);
        QCOMPARE(linkFiguresText(now, last), text);
    }

    // the whole eD2k upload line with and without the figures (its form as UploadManager::logUploads writes it)
    void uploadLine()
    {
        auto line = [](const QString &link) {
            return QStringLiteral("#%1%2 %3 KiB of file data, the client took %4 KiB, part %5 KiB/s, unsent %6 KiB, waited for the limit %7 %, "
                                  "the socket %8 %, a request %9 % (%10 requests), our read %11 %%12")
                .arg(QStringLiteral("1"), QString(), QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("70"),
                     QStringLiteral("0"), QStringLiteral("100"), QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0"), link);
        };
        const QString before = QStringLiteral("#1 0 KiB of file data, the client took 0 KiB, part 0 KiB/s, unsent 70 KiB, waited for the limit 0 %, "
                                              "the socket 100 %, a request 0 % (0 requests), our read 0 %");
        QCOMPARE(line(linkFiguresText(LinkFigures(), LinkFigures())), before);
        QCOMPARE(line(linkFiguresText(figures(0, 0, 0), LinkFigures())),
                 before + QStringLiteral(", its window 0 KiB, sent again 0 KiB, retransmission timeouts 0"));
    }

    void notConnected()
    {
        QTcpSocket s;
        const LinkFigures f = linkFigures(&s);
        QCOMPARE(f.peerWindow, qint64(-1));
        QCOMPARE(f.retransmitted, qint64(-1));
        QCOMPARE(f.timeouts, qint64(-1));
        QCOMPARE(linkFiguresText(linkFigures(nullptr), LinkFigures()), QString());
    }

    // a connected socket: what this system tells, and no warning where it tells nothing (Wine, Windows before 10 1703)
    void connectedSocket()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral(".*")));
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QTcpSocket client;
        client.connectToHost(QHostAddress::LocalHost, server.serverPort());
        QVERIFY(client.waitForConnected(5000));
        QVERIFY(server.waitForNewConnection(5000));
        QTcpSocket *peer = server.nextPendingConnection();
        QVERIFY(peer);
        client.write(QByteArray(4096, 'x'));
        QVERIFY(client.waitForBytesWritten(5000));
        QVERIFY(peer->bytesAvailable() > 0 || peer->waitForReadyRead(5000));
        const LinkFigures f = linkFigures(&client);
        const QString text = linkFiguresText(f, LinkFigures());
        qInfo("LINKFIG the system tells: window %lld, sent again %lld, timeouts %lld, text \"%s\"", f.peerWindow, f.retransmitted,
              f.timeouts, qPrintable(text));
#if defined(Q_OS_LINUX)
        QVERIFY2(f.peerWindow > 0, "Linux 5.4 and later tell the peer's window");
        QCOMPARE(f.retransmitted, qint64(0));   // loopback loses nothing
        QVERIFY(f.timeouts == -1 || f.timeouts == 0);
#elif defined(Q_OS_WIN)
        // all three or none: none where SIO_TCP_INFO is refused (Wine answers WSAEOPNOTSUPP), and then the line as before
        const bool all = f.peerWindow >= 0 && f.retransmitted >= 0 && f.timeouts >= 0;
        const bool none = f.peerWindow < 0 && f.retransmitted < 0 && f.timeouts < 0;
        QVERIFY(all || none);
        if (none) {
            QVERIFY(text.isEmpty());
            QVERIFY(mx::systemTellsNothing());   // the same answer as systemUnsent()'s, asked once
            const LinkFigures again = linkFigures(&client);
            QCOMPARE(again.peerWindow, qint64(-1));
        } else {
            QVERIFY(f.peerWindow > 0);
        }
#else
        QCOMPARE(f.peerWindow, qint64(-1));
        QVERIFY(text.isEmpty());
#endif
    }
};

QTEST_GUILESS_MAIN(TstLinkFigures)
#include "tst_link_figures.moc"
