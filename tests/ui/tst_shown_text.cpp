// SPDX-License-Identifier: GPL-3.0-or-later
// [iss-10] The log marks of user text (mx/log_text.h, «...») are for the log file only: no window, tool tip, status
// text, notice, the local API, the settings file or a chat message ever gets one. A real core with the network
// adapter "Quorvan Adapter" chosen, which this computer does not have: every network and I2P are off and say why,
// naming the adapter; the log names it marked.
//
// Two nets catch a mark that leaks: the sinks of the program call mx::shownText() (the API's answers, the settings
// file, the status of the networks and of I2P, the network log window, the transfer rows, download notices, the
// status bar notice, the tray messages, the Connection Test report, chat sent), and this test reads every text of
// every widget (labels, buttons, tool tips, titles, line edits, the first 200 rows of every list) after a walk
// over the pages. engine_mxcli_no_marks (tests/engine/mxcli_marks.cmake) checks what mxcli prints.
// It cannot see: a text that only a message box shows (modal), a page or a state that the walk does not reach
// (a download that fails, a chat room), a sink that does not call shownText(). A real name that holds « or » is
// told by the check too (it cannot know): logWindowLine and connectionTestReport expect that and check that the
// name is shown exactly; tests/ui/tst_log_privacy.cpp namesWithMarks checks the log and the report side.
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QMutex>
#include <QtCore/QTemporaryDir>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QtTest>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QAbstractItemView>
#include <QtWidgets/QApplication>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMenu>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QTextEdit>

#include "core/network_manager.h"
#include "core/real_core.h"
#include "engine_fakes.h"
#include "mx/diagnostics.h"
#include "mx/i2p.h"
#include "mx/log_text.h"
#include "mx/settings_keys.h"
#include "ui/kit/colors.h"
#include "ui/kit/status_bar.h"
#include "ui/kit/widgets.h"
#include "ui/main_window.h"

using namespace mx;
using namespace mx::ui;

namespace {

const QString kAdapter = QStringLiteral("Quorvan Adapter");   // invented: no computer has it

QStringList g_leaks;      // texts with a mark that reached a sink
QStringList g_logLines;   // what the log got (from any thread)
QMutex g_logMutex;
QtMessageHandler g_previous = nullptr;

bool logged(const QString &line)
{
    QMutexLocker lock(&g_logMutex);
    return g_logLines.contains(line);
}

void onShown(const QString &text, const char *sink) { g_leaks << QStringLiteral("%1: %2").arg(QString::fromLatin1(sink), text); }

void onMessage(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    {
        QMutexLocker lock(&g_logMutex);
        g_logLines << msg;
    }
    if (g_previous) g_previous(type, ctx, msg);
}

bool hasMark(const QString &t) { return t.contains(QChar(kUserTextOpen)) || t.contains(QChar(kUserTextClose)); }

quint16 freePort()
{
    QTcpServer s;
    s.listen(QHostAddress::LocalHost, 0);
    return s.serverPort();
}

// a plain HTTP GET to the local API; the body
QByteArray apiGet(quint16 port, const QString &token, const QString &path)
{
    QTcpSocket s;
    s.connectToHost(QHostAddress::LocalHost, port);
    if (!s.waitForConnected(3000)) return {};
    s.write(QStringLiteral("GET %1 HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer %2\r\nConnection: close\r\n\r\n").arg(path, token).toLatin1());
    QByteArray all;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 5000 && s.state() != QAbstractSocket::UnconnectedState) {
        QTest::qWait(20);
        all += s.readAll();
    }
    all += s.readAll();
    const qsizetype body = all.indexOf("\r\n\r\n");
    return body < 0 ? all : all.mid(body + 4);
}

// every text a person can read in this widget
QStringList textsOf(QWidget *w)
{
    QStringList t{w->toolTip(), w->windowTitle(), w->statusTip(), w->whatsThis(), w->accessibleName()};
    if (auto *x = qobject_cast<QLabel *>(w)) t << x->text();
    if (auto *x = qobject_cast<QAbstractButton *>(w)) t << x->text();
    if (auto *x = qobject_cast<QLineEdit *>(w)) t << x->text() << x->placeholderText();
    if (auto *x = qobject_cast<QPlainTextEdit *>(w)) t << x->toPlainText();
    if (auto *x = qobject_cast<QTextEdit *>(w)) t << x->toPlainText();
    if (auto *x = qobject_cast<WrapLabel *>(w)) t << x->text();
    if (auto *x = qobject_cast<StaticText *>(w)) t << x->text();
    if (auto *x = qobject_cast<StatusBar *>(w)) t << x->text();
    if (auto *x = qobject_cast<QMenu *>(w))
        for (QAction *a : x->actions()) t << a->text() << a->toolTip() << a->statusTip();
    for (QAction *a : w->actions()) t << a->text() << a->toolTip();
    if (auto *v = qobject_cast<QAbstractItemView *>(w); v && v->model()) {
        const QAbstractItemModel *m = v->model();
        for (int c = 0; c < m->columnCount(); ++c) t << m->headerData(c, Qt::Horizontal).toString();
        for (int r = 0; r < std::min(m->rowCount(), 200); ++r)   // the first rows: the same code makes the others
            for (int c = 0; c < m->columnCount(); ++c)
                for (int role : {int(Qt::DisplayRole), int(Qt::ToolTipRole), int(Qt::StatusTipRole)}) t << m->index(r, c).data(role).toString();
    }
    return t;
}

// every text of every window that holds this
QStringList textsWith(const QString &what)
{
    QStringList out;
    for (QWidget *top : QApplication::topLevelWidgets()) {
        QWidgetList all = top->findChildren<QWidget *>();
        all << top;
        for (QWidget *w : all)
            for (const QString &s : textsOf(w))
                if (s.contains(what)) out << s;
    }
    return out;
}

int g_widgets = 0;

QStringList markedTexts()
{
    QStringList out;
    g_widgets = 0;
    const QWidgetList tops = QApplication::topLevelWidgets();
    for (QWidget *top : tops) {
        QWidgetList all = top->findChildren<QWidget *>();
        all << top;
        g_widgets += int(all.size());
        for (QWidget *w : all)
            for (const QString &s : textsOf(w))
                if (hasMark(s)) out << QStringLiteral("%1 (%2): %3").arg(w->objectName(), QString::fromLatin1(w->metaObject()->className()), s);
    }
    out.removeDuplicates();
    return out;
}

} // namespace

class TstShownText : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    RealCore *m_core = nullptr;
    MainWindow *m_mw = nullptr;
    etest::TestPlugin *m_net = nullptr;
    quint16 m_port = 0;
    const QString m_token = QStringLiteral("zorblat-token-0123456789");

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        mx::setShownTextCheck(onShown);
        g_previous = qInstallMessageHandler(onMessage);
        m_net = new etest::TestPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanSearch);
        m_core = static_cast<RealCore *>(createRealCore(m_dir.filePath(QStringLiteral("profile")), {m_net}));
        Settings *s = m_core->settings();
        m_port = freePort();
        s->setValue(keys::api::Enabled, true);
        s->setValue(keys::api::Port, int(m_port));
        s->setValue(keys::api::Token, m_token);
        s->setValue(keys::transfers::IncomingDir, m_dir.filePath(QStringLiteral("incoming")));
        s->setValue(keys::transfers::IncompleteDir, m_dir.filePath(QStringLiteral("incomplete")));
        s->setValue(keys::transfers::MinFreeSpaceMB, 0);
        s->setValue(keys::connection::BindInterface, kAdapter);
        s->setValue(keys::i2p::Enabled, true);
        Colors::instance()->attach(s);
        m_core->start();
        m_mw = new MainWindow(m_core);
        m_mw->resize(1024, 689);
        m_mw->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_mw));
        m_core->network()->connectAll();
    }
    void cleanupTestCase()
    {
        delete m_mw;
        m_core->shutdown();
        delete m_core;
        Colors::instance()->attach(nullptr);
        qInstallMessageHandler(g_previous);
        mx::setShownTextCheck(nullptr);
    }

    // the check itself works: a marked text in a sink is told
    void checkWorks()
    {
        mx::shownText(mx::userText(QStringLiteral("x")), "test");
        QCOMPARE(g_leaks.size(), 1);
        g_leaks.clear();
    }

    void networksSayWhyWithoutMarks()
    {
        const QString why = QStringLiteral("Waiting for the network adapter \"%1\": OctoMX uses no other one").arg(kAdapter);
        QTRY_COMPARE_WITH_TIMEOUT(m_core->network()->status(Net::ED2K).statusText, why, 15000);
        // I2P says it too, as it is
        I2p *i2p = m_core->network()->i2p();
        QVERIFY(i2p);
        QTRY_VERIFY2_WITH_TIMEOUT(i2p->status().text.contains(kAdapter), qPrintable(i2p->status().text), 15000);
        QVERIFY2(!hasMark(i2p->status().text), qPrintable(i2p->status().text));
        // the log names the adapter marked, the program's words stay
        const QString line = QString::fromUtf8("eD2k not started: Waiting for the network adapter \"«%1»\": OctoMX uses no other one").arg(kAdapter);
        QTRY_VERIFY_WITH_TIMEOUT(logged(line), 5000);
    }

    // every page, every text of every widget: no mark
    void windowsHaveNoMarks()
    {
        const QStringList pages = MainWindow::pageIds() << QStringLiteral("hotlist");
        for (const QString &page : pages) {
            m_mw->showPage(page);
            QTest::qWait(300);
            QElapsedTimer t;
            t.start();
            const QStringList bad = markedTexts();
            qInfo("%s: %d widgets, %lld ms", qPrintable(page), g_widgets, qint64(t.elapsed()));
            QVERIFY(g_widgets > 50);
            QVERIFY2(bad.isEmpty(), qPrintable(page + QStringLiteral(": ") + bad.join(QStringLiteral("\n"))));
        }
        QVERIFY2(g_leaks.isEmpty(), qPrintable(g_leaks.join(QLatin1Char('\n'))));
        // the walk sees the texts: the Networks page names the adapter (plainly), a planted mark is found
        m_mw->showPage(QStringLiteral("networks"));
        QTRY_VERIFY_WITH_TIMEOUT(!textsWith(kAdapter).isEmpty(), 5000);
        {
            QLabel planted(mx::userText(QStringLiteral("x")), m_mw);
            QCOMPARE(markedTexts().size(), 1);
        }
    }

    // the log window gets a plugin's line without the marks, and a name with « » in it exactly
    void logWindowLine()
    {
        QString got;
        auto *nm = qobject_cast<NetworkManager *>(m_core->network());
        QVERIFY(nm);
        const QMetaObject::Connection c = connect(nm, &NetworkManager::logMessage, this, [&got](Net, const QString &t) { got = t; });
        const QString name = QString::fromUtf8("Zibble «cut» » quinvex.mkv");
        emit m_net->logMessage(QStringLiteral("upload of %1 stopped: no longer shared").arg(mx::userText(name)));
        disconnect(c);
        QCOMPARE(got, QStringLiteral("upload of %1 stopped: no longer shared").arg(name));
        QVERIFY(logged(QStringLiteral("eD2k: upload of %1 stopped: no longer shared").arg(mx::userText(name))));
        g_leaks.clear();   // the name itself holds « » (told by the check, rightly the real name)
    }

    // the Connection Test report has the last warnings of the log: without the marks, names exactly
    void connectionTestReport()
    {
        const QString name = QString::fromUtf8("Quorvan «Zibble» 1080p");
        QDir().mkpath(m_dir.filePath(QStringLiteral("profile/logs")));
        QFile log(m_dir.filePath(QStringLiteral("profile/logs/octomx.log")));
        QVERIFY(log.open(QIODevice::Append));
        log.write(QStringLiteral("2026-12-12 10:00:00.000 W mx.engine: cannot write %1: no space left\n").arg(mx::userText(name)).toUtf8());
        log.close();
        DiagnosticsService *d = m_core->diagnostics();
        QVERIFY(d);
        const QString text = diagReportText(d->report(), false);
        QVERIFY2(text.contains(QStringLiteral("cannot write %1: no space left").arg(name)), qPrintable(text));
        QCOMPARE(g_leaks.size(), 1);   // the real name holds « »: told, and rightly shown as it is
        QVERIFY(g_leaks.first().startsWith(QLatin1String("connection test report: ")));
        g_leaks.clear();
    }

    // the local API's answers and the settings file
    void apiAndSettingsHaveNoMarks()
    {
        for (const QString &path : {QStringLiteral("/api/v1/status"), QStringLiteral("/api/v1/downloads"), QStringLiteral("/api/v1/searches")}) {
            const QByteArray body = apiGet(m_port, m_token, path);
            QVERIFY2(!body.isEmpty(), qPrintable(path));
            QVERIFY2(!hasMark(QString::fromUtf8(body)), qPrintable(path + QStringLiteral(": ") + QString::fromUtf8(body)));
        }
        m_core->settings()->sync();
        QFile f(m_dir.filePath(QStringLiteral("profile/settings.json")));
        if (f.open(QIODevice::ReadOnly)) QVERIFY(!hasMark(QString::fromUtf8(f.readAll())));
        QVERIFY2(g_leaks.isEmpty(), qPrintable(g_leaks.join(QLatin1Char('\n'))));
    }
};

QTEST_MAIN(TstShownText)
#include "tst_shown_text.moc"
