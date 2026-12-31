// SPDX-License-Identifier: GPL-3.0-or-later
// [safe-1] The real program (octomx, the real core, the HTTP network) downloads a file from a local
// throttled HTTP server and is stopped in the middle; started again it finishes the file, which
// must have the right hash:
//   sigterm   SIGTERM: the safe quit runs (log, exit code 0, the running mark is gone)
//   sigkill   SIGKILL: the next start says once that OctoMX was not closed properly
//   slowquit  the script's quit (the same path as the menu, the window, the tray and the update
//             install) while the disk is slow: the "Closing: saving downloads..." window is shown,
//             the quit waits until everything is written and goes away by itself
//   closenow  the same, with "Close now" pressed in that window: nothing recorded is lost
// Linux and macOS only (Windows has no SIGTERM; its console handler and end-session path are in
// src/app/main.cpp and mx/quit_signals.cpp).
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QProcess>
#include <QtTest/QTest>

#include "test_server.h"

#ifndef Q_OS_WIN
#include <sys/stat.h>

#include <csignal>
#endif

namespace {
const qint64 kSize = qint64(48) << 20;
const QByteArray kPath = "/f/safe-app.bin";

QString root()
{
    const QString d = QCoreApplication::applicationDirPath() + QStringLiteral("/safe-app-data");
    QDir().mkpath(d);
    return d;
}

QByteArray readAll(const QString &p)
{
    QFile f(p);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}
} // namespace

class TstSafeApp : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void cleanupTestCase();
    void sigterm() { scenario(QStringLiteral("sigterm")); }
    void sigkill() { scenario(QStringLiteral("sigkill")); }
    void slowquit() { scenario(QStringLiteral("slowquit")); }
    void closenow() { scenario(QStringLiteral("closenow")); }
    void brokenPipe();

private:
    void scenario(const QString &how);
    bool startApp(QProcess &p, const QString &profile, const QStringList &script, const QStringList &links,
                  const QProcessEnvironment &extra = QProcessEnvironment());
    void writeSettings(const QString &profile);
    std::unique_ptr<mxtest::TestServer> m_srv;
    QByteArray m_want;
};

void TstSafeApp::initTestCase()
{
#ifdef Q_OS_WIN
    QSKIP("SIGTERM / SIGKILL: Linux and macOS");
#endif
    QVERIFY(QFileInfo::exists(QStringLiteral(MX_OCTOMX_EXE)));
    QDir(root()).removeRecursively();
    m_srv = std::make_unique<mxtest::TestServer>();
    m_srv->start();
    QVERIFY(QTest::qWaitFor([&] { return m_srv->port() > 0; }, 5000));
    m_want = QCryptographicHash::hash(mxtest::generated(mxtest::seedFor(kPath, 0), 0, kSize), QCryptographicHash::Sha1);
}

void TstSafeApp::cleanupTestCase()
{
    if (m_srv) {
        m_srv->quit();
        m_srv->wait(5000);
        m_srv.reset();
    }
    if (!qEnvironmentVariableIsSet("MX_SAFE_APP_KEEP")) QDir(root()).removeRecursively();   // kept: logs and closing.png
}

void TstSafeApp::writeSettings(const QString &profile)
{
    QDir().mkpath(profile);
    QFile f(profile + QStringLiteral("/settings.json"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QStringLiteral(R"({ "bt/enabled": false, "ed2k/enabled": false, "kad/enabled": false, "gnutella/enabled": false,
  "http/enabled": true, "overlay/enabled": false, "web/enabled": false, "rats/enabled": false,
  "connection/upnp": false, "connection/natpmp": false, "misc/logLevel": "debug",
  "transfers/incomingDir": "%1/incoming", "transfers/incompleteDir": "%1/incomplete",
  "internal/wizardDone": true, "internal/termsAccepted": 1 })").arg(profile).toUtf8());
}

bool TstSafeApp::startApp(QProcess &p, const QString &profile, const QStringList &script, const QStringList &links,
                          const QProcessEnvironment &extra)
{
    const QString s = profile + QStringLiteral("/run.script");
    QFile f(s);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.write(script.join(QLatin1Char('\n')).toUtf8() + '\n');
    f.close();
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
    env.insert(QStringLiteral("MX_OVERLAY_DISCOVERY"), QStringLiteral("0"));
    env.insert(QStringLiteral("HOME"), profile + QStringLiteral("/home"));
    env.insert(QStringLiteral("XDG_CONFIG_HOME"), profile + QStringLiteral("/home/.config"));
    env.insert(QStringLiteral("XDG_DATA_HOME"), profile + QStringLiteral("/home/.local/share"));
    for (const QString &k : extra.keys()) env.insert(k, extra.value(k));
    p.setProcessEnvironment(env);
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.setStandardOutputFile(profile + QStringLiteral("/stdout.txt"), QIODevice::Append);
    p.start(QStringLiteral(MX_OCTOMX_EXE), QStringList{QStringLiteral("--profile"), profile, QStringLiteral("--script"), s} + links);
    return p.waitForStarted(10000);
}

void TstSafeApp::scenario(const QString &how)
{
    const QString profile = root() + QLatin1Char('/') + how;
    QDir(profile).removeRecursively();
    writeSettings(profile);
    const QString url = QString::fromLatin1(m_srv->base() + kPath) + QStringLiteral("?size=%1&rate=%2").arg(kSize).arg(4 << 20);
    const QString log = profile + QStringLiteral("/logs/octomx.log");
    const QString incoming = profile + QStringLiteral("/incoming/safe-app.bin");
    auto partBytes = [&] {
        qint64 n = 0;
        for (const QFileInfo &fi : QDir(profile + QStringLiteral("/incomplete")).entryInfoList({QStringLiteral("*.part")}, QDir::Files)) n += fi.size();
        return n;
    };
    QProcessEnvironment extra;
    QStringList first = {QStringLiteral("wait 600000")};
    if (how == QLatin1String("slowquit") || how == QLatin1String("closenow")) {
        extra.insert(QStringLiteral("MX_TEST_SLOW_WRITE_MS"), QStringLiteral("60"));   // a slow disk: writes pile up
        extra.insert(QStringLiteral("MX_TEST_CLOSING_SHOT"), profile + QStringLiteral("/closing.png"));
        if (how == QLatin1String("closenow")) extra.insert(QStringLiteral("MX_TEST_CLOSE_NOW_MS"), QStringLiteral("1500"));
        first = {QStringLiteral("wait 6000"), QStringLiteral("quit")};
    }
    QProcess a;
    QVERIFY(startApp(a, profile, first, {url}, extra));
    QVERIFY2(QTest::qWaitFor([&] { return partBytes() >= (qint64(8) << 20); }, 60000), "the download did not start");
    if (how == QLatin1String("sigterm")) ::kill(pid_t(a.processId()), SIGTERM);   // the program this test started
    else if (how == QLatin1String("sigkill")) ::kill(pid_t(a.processId()), SIGKILL);
    if (how == QLatin1String("slowquit")) {
        // [mac-617] the slow quit writes every piece the network handed over before the quit, one by one, each 60 ms
        // late: how long that takes follows the number of pieces, not the bytes. With loopback segments of 1500 bytes
        // (the Mac test machines, .github/workflows) the pieces are small and many: the Mac runners wrote for about 110 s
        // to more than 180 s, Linux for 25 to 35 s. The wait goes on while the program writes to the part file (its
        // blocks on the disk or its time of change move) and ends with a fault when nothing is written for 60 s, or at
        // 9 minutes (the program's own last resort is 10)
        auto written = [&] {
            QList<qint64> sig;
            for (const QFileInfo &fi : QDir(profile + QStringLiteral("/incomplete")).entryInfoList({QStringLiteral("*.part")}, QDir::Files)) {
                struct stat st {};
                sig << (::stat(QFile::encodeName(fi.filePath()).constData(), &st) == 0 ? qint64(st.st_blocks) : -1)
                    << fi.lastModified().toMSecsSinceEpoch();
            }
            return sig << QFileInfo(incoming).size();
        };
        QElapsedTimer all, still;
        all.start();
        still.start();
        QList<qint64> last = written();
        while (a.state() != QProcess::NotRunning && !a.waitForFinished(1000)) {
            if (const QList<qint64> now = written(); now != last) {
                last = now;
                still.restart();
            }
            if (still.elapsed() > 60000 || all.elapsed() > 540000) break;
        }
        const QString said = QString::fromUtf8(readAll(profile + QStringLiteral("/stdout.txt")));
        const qsizetype at = said.indexOf(QLatin1String("safe quit: waited"));
        qInfo("slowquit: ended %lld s after the download was seen%s%s", all.elapsed() / 1000, at >= 0 ? ", the program: " : "",
              at >= 0 ? qPrintable(said.mid(at, said.indexOf(QLatin1Char('\n'), at) - at)) : "");
        QVERIFY2(a.state() == QProcess::NotRunning,
                 qPrintable(QStringLiteral("still running after %1 s, nothing written for %2 s; its log:\n%3")
                                .arg(all.elapsed() / 1000).arg(still.elapsed() / 1000).arg(QString::fromUtf8(readAll(log)).right(1500))));
    } else {
        QVERIFY(a.waitForFinished(180000));
    }
    const QString text = QString::fromUtf8(readAll(log));
    const QString out = QString::fromUtf8(readAll(profile + QStringLiteral("/stdout.txt")));
    if (how == QLatin1String("sigkill")) {
        QCOMPARE(a.exitStatus(), QProcess::CrashExit);
        QVERIFY(QFileInfo::exists(profile + QStringLiteral("/octomx.running")));
    } else {
        QCOMPARE(a.exitStatus(), QProcess::NormalExit);
        QCOMPARE(a.exitCode(), 0);
        QVERIFY2(text.contains(QLatin1String("engine shut down")), qPrintable(text.right(2000)));
        QVERIFY(!QFileInfo::exists(profile + QStringLiteral("/octomx.running")));
    }
    if (how == QLatin1String("sigterm")) QVERIFY2(out.contains(QLatin1String("SIGTERM: closing safely")) || text.contains(QLatin1String("SIGTERM")), qPrintable(out.right(1500)));
    if (how == QLatin1String("slowquit")) {
        QVERIFY2(text.contains(QLatin1String("every download is saved")), qPrintable(text.right(2000)));
        QVERIFY2(QFileInfo::exists(profile + QStringLiteral("/closing.png")), "the closing window was not shown");
    }
    if (how == QLatin1String("closenow"))
        QVERIFY2(out.contains(QLatin1String("Close now")) || text.contains(QLatin1String("Close now")), qPrintable(out.right(1500)));
    qInfo("%s: stopped with %lld bytes in the part file", qPrintable(how), partBytes());
    // started again: it finishes the file
    QProcess b;
    QVERIFY(startApp(b, profile, {QStringLiteral("wait 600000")}, {}));
    QVERIFY2(QTest::qWaitFor([&] { return QFileInfo::exists(incoming) && QFileInfo(incoming).size() == kSize; }, 120000),
             qPrintable(QString::fromUtf8(readAll(log)).right(1500)));
    QTest::qWait(500);
    const QString text2 = QString::fromUtf8(readAll(log));
    if (how == QLatin1String("sigkill")) QVERIFY(text2.contains(QLatin1String("was not closed properly")));
    ::kill(pid_t(b.processId()), SIGTERM);
    QVERIFY(b.waitForFinished(60000));
    QCOMPARE(QCryptographicHash::hash(readAll(incoming), QCryptographicHash::Sha1).toHex(), m_want.toHex());
    // [ui-k] issue 19: "Download complete" was said when it finished, and not again at the next start
    const QString said = QStringLiteral("download complete, said once");
    auto announced = [&] { return QString::fromUtf8(readAll(log) + readAll(profile + QStringLiteral("/stdout.txt"))).count(said); };
    const auto before = announced();
    QVERIFY(before > 0);
    QProcess c;
    QVERIFY(startApp(c, profile, {QStringLiteral("wait 2500"), QStringLiteral("expect-rows downloadList 1"), QStringLiteral("quit")}, {}));
    QVERIFY(c.waitForFinished(60000));
    QCOMPARE(c.exitCode(), 0);
    QCOMPARE(announced(), before);
    QVERIFY(!QFileInfo::exists(profile + QStringLiteral("/octomx.running")));
    QCOMPARE(QDir(profile + QStringLiteral("/incoming")).entryList(QDir::Files | QDir::Hidden), QStringList{QStringLiteral("safe-app.bin")});
}

// [macsafe-618] SIGPIPE is ignored from the start of main(), not only once Qt has written to a TCP socket: the program,
// told to start with no download and no network of its own in use, gets SIGPIPE as soon as its log is there and again
// over two seconds, and goes on; SIGTERM then ends it safely
void TstSafeApp::brokenPipe()
{
    const QString profile = root() + QStringLiteral("/brokenpipe");
    QDir(profile).removeRecursively();
    writeSettings(profile);
    const QString log = profile + QStringLiteral("/logs/octomx.log");
    QProcess a;
    QVERIFY(startApp(a, profile, {QStringLiteral("wait 600000")}, {}));
    QVERIFY2(QTest::qWaitFor([&] { return QFileInfo::exists(log) || a.state() == QProcess::NotRunning; }, 30000), "no log");
    for (int i = 0; i < 5 && a.state() == QProcess::Running; ++i) {
        ::kill(pid_t(a.processId()), SIGPIPE);   // the program this test started
        QTest::qWait(500);
    }
    QVERIFY2(a.state() == QProcess::Running,
             qPrintable(QStringLiteral("ended (exit status %1, code %2) by SIGPIPE").arg(int(a.exitStatus())).arg(a.exitCode())));
    ::kill(pid_t(a.processId()), SIGTERM);
    QVERIFY(a.waitForFinished(60000));
    QCOMPARE(a.exitStatus(), QProcess::NormalExit);
    QCOMPARE(a.exitCode(), 0);
}

QTEST_GUILESS_MAIN(TstSafeApp)
#include "tst_safe_app.moc"
