// SPDX-License-Identifier: GPL-3.0-or-later
// [localidx-618] The question about web search indexes of the user's files that send their requests only to this
// computer or its network (ServerEntry::localAsk), with the demo core and the real main window:
//   - asked once, on the window's thread, once the window is on the screen (not while it is minimized);
//   - No is the default button (Enter and Esc answer no); no leaves the index off, and it is not asked again;
//   - several indexes at once are one question that names them (up to 10, then "and N more");
//   - Switch On of an index that waits asks first; no leaves it off, yes switches it on.
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "uib_helpers.h"
#include "ui/kit/quit_guard.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/plain_text.h"
#include "ui/kit/theme.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/models/server_model.h"
#include "ui/kit/list_view.h"
#include <QtWidgets/QLabel>
#include "ui/pages/networks/local_indexes.h"
#include "ui/pages/networks/server_actions.h"
#include "ui/pages/networks_page.h"

using namespace mx;
using namespace mx::ui;

namespace {
ServerEntry localIndex(const QString &id, LocalAsk ask = LocalAsk::AskNow)
{
    ServerEntry e;
    e.net = Net::Web;
    e.id = id;
    e.name = QStringLiteral("Sample Index ") + id;
    e.address = QStringLiteral("http://127.0.0.1:9117/");
    e.description = TypedText::outside(QStringLiteral("127.0.0.1"));
    e.state = ConnState::Disconnected;
    e.localAsk = ask;
    e.localAskKey = QStringLiteral("key-of-") + id;
    e.localAskHost = QStringLiteral("127.0.0.1:9117");
    return e;
}

// what a question box showed, and how it was answered
struct Asked {
    QString text;
    QString objectName;
    bool defaultIsNo = false;
    bool escapeIsNo = false;
    bool plain = false;   // [localidx-618] review: the box's own text format, whatever the app-wide rule does
};

// [mac-618] no function waits for ever (as in tst_iss13): one that has not finished after 30 s (they need 5 s at most) gets
// its windows closed as a quit closes them, and cleanup() fails it; one that still has not returned 15 s later (a loop that
// serves no event of Qt: a native alert of macOS) ends the program with a FAIL! line. MX_LOCALIDX_WATCHDOG_MS: another time
// for the first stage (the second comes half of it later), to see it work
class Watchdog {
public:
    // `late` is set on the window's thread
    Watchdog(const char *function, QString *late) : m_thread([this, name = QByteArray(function), late] { run(name, late); }) {}
    ~Watchdog()
    {
        {
            std::lock_guard<std::mutex> l(m_lock);
            m_done = true;
        }
        m_cv.notify_all();
        m_thread.join();
    }

private:
    void run(const QByteArray &name, QString *late)
    {
        const int env = qEnvironmentVariableIntValue("MX_LOCALIDX_WATCHDOG_MS");
        const std::chrono::milliseconds soft(env > 0 ? env : 30000);
        const auto done = [this] { return m_done; };
        std::unique_lock<std::mutex> l(m_lock);
        if (m_cv.wait_for(l, soft, done)) return;
        QMetaObject::invokeMethod(qApp, [name, late] {
            *late = QString::fromLatin1(name);
            quit::begin();   // rejects the boxes that wait, and no new one shows
        }, Qt::QueuedConnection);
        if (m_cv.wait_for(l, soft / 2, done)) return;
        std::fprintf(stderr, "FAIL!  : TstLocalIndexQuestion::%s() did not return after %lld ms: a box nobody can answer (a native alert?)\n",
                     name.constData(), static_cast<long long>((soft + soft / 2).count()));
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(3);
    }
    std::mutex m_lock;
    std::condition_variable m_cv;
    bool m_done = false;
    std::thread m_thread;   // the last member: it uses the others
};
} // namespace

class TstLocalIndexQuestion : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    std::unique_ptr<Watchdog> m_watchdog;
    QString m_late;   // the function the watchdog had to end
    NetworkService *net() const { return m_app.core->network(); }
    ServerEntry row(const QString &id) const
    {
        for (const ServerEntry &e : net()->servers(Net::Web))
            if (e.id == id) return e;
        return ServerEntry();
    }
    // the questions that show within `ms` while `what` runs, answered with `answer` (a key: Enter, Escape; or a button)
    QList<Asked> questions(const std::function<void()> &what, const QVariant &answer, int ms = 1500)
    {
        QList<Asked> asked;
        QTimer t;
        // [mac-618] each box is answered once: on macOS Esc is QAbstractButton::animateClick() (qmessagebox.cpp), which clicks
        // 100 ms later and starts those 100 ms again at each call; an Esc every 10 ms kept the box open for good
        QPointer<QMessageBox> answered;
        connect(&t, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box || box == answered) return;
            answered = box;
            Asked a;
            a.text = box->text();
            a.objectName = box->objectName();
            a.defaultIsNo = box->defaultButton() == box->button(QMessageBox::No);
            a.escapeIsNo = box->escapeButton() == box->button(QMessageBox::No);
            a.plain = box->textFormat() == Qt::PlainText;
            asked << a;
            if (answer.typeId() == QMetaType::Int && (answer.toInt() == Qt::Key_Return || answer.toInt() == Qt::Key_Escape))
                QTest::keyClick(box, Qt::Key(answer.toInt()));
            else
                box->button(QMessageBox::StandardButton(answer.toUInt()))->click();
        });
        t.start(10);
        if (what) what();
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < ms) QTest::qWait(20);
        t.stop();
        return asked;
    }

private slots:
    void initTestCase()
    {
        {
            // [mac-618] Qt's own box, as in the program: the question comes from a timer inside QTest::qWait(), and in a native
            // alert opened there Qt for macOS serves no timer, so that nothing of this test could answer it
            const QMessageBox box(QMessageBox::Warning, QStringLiteral("OctoMX"), QStringLiteral("text"));
            QVERIFY2(box.testOption(QMessageBox::Option::DontUseNativeDialog), "message boxes may be native here: main() must set up the program's look");
        }
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
    }
    void init()
    {
        if (!m_late.isEmpty()) QSKIP(qPrintable(m_late + QStringLiteral("() did not finish in time")));
        m_watchdog = std::make_unique<Watchdog>(QTest::currentTestFunction(), &m_late);
    }
    void cleanup()
    {
        const bool watched = m_watchdog != nullptr;
        m_watchdog.reset();
        for (const ServerEntry &e : net()->servers(Net::Web))
            if (e.id.startsWith(QLatin1String("home"))) net()->removeServer(Net::Web, e.id);
        if (m_app.mw->isMinimized()) m_app.mw->showNormal();
        if (!watched || m_late.isEmpty()) return;
        quit::resetForTest();
        QFAIL(qPrintable(m_late + QStringLiteral("() did not finish in time: the watchdog closed its windows")));
    }

    // one index that waits: one question, with the owner's words, No the default and the Escape button; yes: used, and
    // never asked again
    void askedOnceYes()
    {
        const QList<Asked> asked = questions([this] { mockInsertServer(m_app.core, localIndex(QStringLiteral("home1"))); },
                                             uint(QMessageBox::Yes));
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked.first().objectName, QStringLiteral("localIndexQuestion"));
        QVERIFY(asked.first().defaultIsNo);
        QVERIFY(asked.first().escapeIsNo);
        QVERIFY(asked.first().plain);
        QCOMPARE(asked.first().text, QStringLiteral("The search index Sample Index home1 (127.0.0.1:9117) sends its requests to devices in your "
                                                    "own network. Use it only if you made it or trust who did.\n\nUse this index?"));
        QCOMPARE(row(QStringLiteral("home1")).localAsk, LocalAsk::None);
        QCOMPARE(row(QStringLiteral("home1")).state, ConnState::Connected);
        emit net()->serversChanged(Net::Web);   // the list changes again: nothing more to ask
        QVERIFY(questions({}, uint(QMessageBox::Yes), 800).isEmpty());
    }

    // Enter answers no (the default button), so does Escape: the index stays off, its row asks at Switch On, and the
    // window does not ask again on its own
    void enterAndEscapeSayNo()
    {
        for (const int key : {int(Qt::Key_Return), int(Qt::Key_Escape)}) {
            const QString id = key == Qt::Key_Return ? QStringLiteral("home-enter") : QStringLiteral("home-esc");
            const QList<Asked> asked = questions([&] { mockInsertServer(m_app.core, localIndex(id)); }, key);
            QCOMPARE(asked.size(), 1);
            QCOMPARE(row(id).localAsk, LocalAsk::AskBeforeOn);
            QCOMPARE(row(id).state, ConnState::Disconnected);
            emit net()->serversChanged(Net::Web);
            QVERIFY(questions({}, uint(QMessageBox::Yes), 800).isEmpty());
        }
    }

    // twelve at once: ONE question, ten names and "and 2 more"; yes takes them all
    void severalAreOneQuestion()
    {
        const QList<Asked> asked = questions([this] {
            for (int i = 0; i < 12; ++i) mockInsertServer(m_app.core, localIndex(QStringLiteral("home%1").arg(i, 2, 10, QLatin1Char('0'))));
        }, uint(QMessageBox::Yes));
        QCOMPARE(asked.size(), 1);
        const QStringList lines = asked.first().text.split(QLatin1Char('\n'));
        QCOMPARE(lines.first(), QStringLiteral("These search indexes send their requests to devices in your own network:"));
        QCOMPARE(lines.at(1), QStringLiteral("Sample Index home00 (127.0.0.1:9117)"));
        QCOMPARE(lines.at(10), QStringLiteral("Sample Index home09 (127.0.0.1:9117)"));
        QCOMPARE(lines.at(11), QStringLiteral("and 2 more"));
        QVERIFY(asked.first().text.endsWith(QLatin1String("Use them only if you made them or trust who did.\n\nUse these indexes?")));
        QVERIFY(asked.first().defaultIsNo);
        for (int i = 0; i < 12; ++i) QCOMPARE(row(QStringLiteral("home%1").arg(i, 2, 10, QLatin1Char('0'))).localAsk, LocalAsk::None);
    }

    // not while the window is minimized: asked when it comes back
    void waitsForTheWindow()
    {
        m_app.mw->showMinimized();
        QTRY_VERIFY(m_app.mw->isMinimized());
        QVERIFY(questions([this] { mockInsertServer(m_app.core, localIndex(QStringLiteral("home-later"))); }, uint(QMessageBox::No), 1000).isEmpty());
        QCOMPARE(row(QStringLiteral("home-later")).localAsk, LocalAsk::AskNow);
        const QList<Asked> asked = questions([this] { m_app.mw->showNormal(); }, uint(QMessageBox::No));
        QCOMPARE(asked.size(), 1);
        QCOMPARE(row(QStringLiteral("home-later")).localAsk, LocalAsk::AskBeforeOn);
    }

    // Switch On of an index that waits: the question first; no leaves it off, yes switches it on. One question for the
    // selection, the other rows are switched on all the same
    void switchOnAsksFirst()
    {
        mockInsertServer(m_app.core, localIndex(QStringLiteral("home-off"), LocalAsk::AskBeforeOn));
        auto *page = m_app.mw->findChild<NetworksPage *>();
        QVERIFY(page);
        const ServerActions actions(page);
        QList<Asked> asked = questions([&] { actions.connectRows({ServerActions::serverRow(row(QStringLiteral("home-off")))}, true); }, uint(QMessageBox::No), 600);
        QCOMPARE(asked.size(), 1);
        QVERIFY(asked.first().defaultIsNo);
        QCOMPARE(row(QStringLiteral("home-off")).localAsk, LocalAsk::AskBeforeOn);
        QCOMPARE(row(QStringLiteral("home-off")).state, ConnState::Disconnected);
        asked = questions([&] { actions.connectRows({ServerActions::serverRow(row(QStringLiteral("home-off")))}, true); }, uint(QMessageBox::Yes), 600);
        QCOMPARE(asked.size(), 1);
        QCOMPARE(row(QStringLiteral("home-off")).localAsk, LocalAsk::None);
        QCOMPARE(row(QStringLiteral("home-off")).state, ConnState::Connected);
        // an index of the internet: Switch On asks nothing
        ServerEntry pub = localIndex(QStringLiteral("home-public"), LocalAsk::None);
        pub.localAskKey.clear();
        mockInsertServer(m_app.core, pub);
        asked = questions([&] { actions.connectRows({ServerActions::serverRow(row(QStringLiteral("home-public")))}, true); }, uint(QMessageBox::No), 400);
        QVERIFY(asked.isEmpty());
        QCOMPARE(row(QStringLiteral("home-public")).state, ConnState::Connected);
    }

    // [localidx-618] review: each index with where its requests go; one the user had allowed before its definition
    // changed is said so; under Hide Addresses the address is masked as a row's address is
    void changedAndWhereItGoes()
    {
        ServerEntry changed = localIndex(QStringLiteral("home-c1"));
        changed.localAskChanged = true;
        changed.localAskHost = QStringLiteral("192.168.1.20:9117");
        QList<Asked> asked = questions([&] {
            mockInsertServer(m_app.core, localIndex(QStringLiteral("home-c0")));
            mockInsertServer(m_app.core, changed);
        }, uint(QMessageBox::No));
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked.first().text, QStringLiteral("These search indexes send their requests to devices in your own network:\n"
                                                    "Sample Index home-c0 (127.0.0.1:9117)\nSample Index home-c1 (192.168.1.20:9117)\n\n"
                                                    "Use them only if you made them or trust who did.\n\n"
                                                    "Changed since you allowed it: Sample Index home-c1 (192.168.1.20:9117)\n\nUse these indexes?"));
        auto *page = m_app.mw->findChild<NetworksPage *>();
        page->setAddressesHidden(true);
        const auto shown = qScopeGuard([page] { page->setAddressesHidden(false); });
        ServerEntry again = localIndex(QStringLiteral("home-c2"));
        again.localAskChanged = true;
        asked = questions([&] { mockInsertServer(m_app.core, again); }, uint(QMessageBox::No));
        QCOMPARE(asked.size(), 1);
        QVERIFY2(!asked.first().text.contains(QLatin1String("127.0.0.1")), qPrintable(asked.first().text));
        QVERIFY2(asked.first().text.contains(QStringLiteral("Sample Index home-c2 (") + shownAddress(QStringLiteral("127.0.0.1:9117")) + QLatin1Char(')')),
                 qPrintable(asked.first().text));
        QVERIFY(asked.first().text.contains(QLatin1String("\n\nChanged since you allowed it: Sample Index home-c2 (")));
    }

    // [localidx-618] review 3: the box names every place a definition sends to (each masked as a row's address), at
    // most 4, then "and N more"
    void everyPlaceIsNamed()
    {
        ServerEntry two = localIndex(QStringLiteral("home-two"));
        two.localAskHost = QStringLiteral("nas.local:9117 192.168.1.1");
        QCOMPARE(LocalIndexQuestion::shownIndex(two), QStringLiteral("Sample Index home-two (nas.local:9117, 192.168.1.1)"));
        ServerEntry many = localIndex(QStringLiteral("home-many"));
        many.localAskHost = QStringLiteral("a.local b.local c.local d.local e.local f.local");
        QCOMPARE(LocalIndexQuestion::shownIndex(many), QStringLiteral("Sample Index home-many (a.local, b.local, c.local, d.local, and 2 more)"));
        auto *page = m_app.mw->findChild<NetworksPage *>();
        page->setAddressesHidden(true);
        const QString hidden = LocalIndexQuestion::shownIndex(two);
        const QString word = shownAddress(QStringLiteral("x"));
        page->setAddressesHidden(false);
        QVERIFY2(!hidden.contains(QLatin1String("nas.local")) && !hidden.contains(QLatin1String("192.168")), qPrintable(hidden));
        QCOMPARE(hidden, QStringLiteral("Sample Index home-two (%1, %1)").arg(word));
    }

    // [localidx-618] review 3: once a quit has begun, Switch On does nothing (no question, no other row switched on)
    void nothingSwitchedDuringAQuit()
    {
        ServerEntry pub = localIndex(QStringLiteral("home-q-public"), LocalAsk::None);
        pub.localAskKey.clear();
        mockInsertServer(m_app.core, pub);
        mockInsertServer(m_app.core, localIndex(QStringLiteral("home-q-wait"), LocalAsk::AskBeforeOn));
        ServerEntry on = pub;
        on.id = QStringLiteral("home-q-on");
        on.state = ConnState::Connected;
        mockInsertServer(m_app.core, on);
        auto *page = m_app.mw->findChild<NetworksPage *>();
        const ServerActions actions(page);
        quit::begin();
        const auto reset = qScopeGuard([] { quit::resetForTest(); });
        const QList<Asked> asked = questions([&] {
            actions.connectRows({ServerActions::serverRow(row(QStringLiteral("home-q-public"))), ServerActions::serverRow(row(QStringLiteral("home-q-wait")))}, true);
        }, uint(QMessageBox::Yes), 400);
        QVERIFY(asked.isEmpty());
        QCOMPARE(row(QStringLiteral("home-q-public")).state, ConnState::Disconnected);
        QCOMPARE(row(QStringLiteral("home-q-wait")).localAsk, LocalAsk::AskBeforeOn);
        actions.connectRows({ServerActions::serverRow(row(QStringLiteral("home-q-on")))}, false);   // nor switched off
        QCOMPARE(row(QStringLiteral("home-q-on")).state, ConnState::Connected);
    }

    // [localidx-618] review 3: the Web list of the network's view says why such a row is off, with the row's words
    void theWebViewSaysWhy()
    {
        mockSetMapChange(m_app.core, [](NetworkMap &m) {
            if (m.id != mapIdOf(Net::Web)) return;
            for (const char *id : {"home-v-wait", "home-v-no"}) {
                MapNode n;
                n.id = QLatin1String(id);
                n.name = n.id;
                m.nodes << n;
            }
        });
        const auto back = qScopeGuard([this] { mockSetMapChange(m_app.core, {}); });
        ServerEntry no = localIndex(QStringLiteral("home-v-no"), LocalAsk::AskBeforeOn);
        no.localAskRefused = true;
        mockInsertServer(m_app.core, localIndex(QStringLiteral("home-v-wait"), LocalAsk::AskBeforeOn));
        mockInsertServer(m_app.core, no);
        auto *page = m_app.mw->findChild<NetworksPage *>();
        QVERIFY(page->selectSubTab(QStringLiteral("web")));
        NetworkTab *tab = page->tab(Net::Web);
        int stateColumn = -1;
        for (int c = 0; c < tab->model()->columnCount(); ++c)
            if (tab->model()->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString() == QLatin1String("State")) stateColumn = c;
        QVERIFY(stateColumn >= 0);
        const auto stateOf = [&](const QString &id) {
            const QModelIndex i = tab->model()->indexOf(id);
            return i.isValid() ? i.sibling(i.row(), stateColumn).data().toString() : QString();
        };
        QTRY_COMPARE(stateOf(QStringLiteral("home-v-wait")), QStringLiteral("Switched off (waits for your answer)"));
        QTRY_COMPARE(stateOf(QStringLiteral("home-v-no")), QStringLiteral("Switched off (not allowed by you)"));
    }

    // [localidx-618] review: a box the program closes without a button (no quit) is no answer either: nothing stored,
    // and the window asks again
    void aCloseByTheProgramAsksAgain()
    {
        int shown = 0;
        QTimer t;
        connect(&t, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box) return;
            if (++shown == 1) box->reject();
            else box->button(QMessageBox::No)->click();
        });
        t.start(10);
        mockInsertServer(m_app.core, localIndex(QStringLiteral("home-closed")));
        QTRY_VERIFY_WITH_TIMEOUT(shown >= 1, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(shown >= 2, 5000);
        t.stop();
        QCOMPARE(shown, 2);
        QCOMPARE(row(QStringLiteral("home-closed")).localAsk, LocalAsk::AskBeforeOn);
    }

    // [review] a hostile name in the one-index question (its first line, where Qt's rich-text guess looks): shown as
    // its characters, the rest of the question not swallowed by "<!--"
    void hostileNameIsPlain()
    {
        QVERIFY(qApp->property("mxPlainTextRule").toBool());   // installed by main(), as in the program
        ServerEntry e = localIndex(QStringLiteral("home-html"));
        e.name = QStringLiteral("<b>Sample</b> <a href=\"http://192.168.1.1/\">Index</a><img src=\"file:///etc/hostname\"><!--");
        bool plain = false, sawLabel = false;
        QString shown;
        QTimer t;
        connect(&t, &QTimer::timeout, this, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box) return;
            if (auto *label = box->findChild<QLabel *>(QStringLiteral("qt_msgbox_label"))) {
                sawLabel = true;
                plain = !showsRichText(label);
                shown = label->text();
            }
            box->button(QMessageBox::No)->click();
        });
        t.start(10);
        mockInsertServer(m_app.core, e);
        QTRY_VERIFY_WITH_TIMEOUT(sawLabel, 3000);
        t.stop();
        qInfo() << "label text:" << shown << "plain:" << plain;
        QVERIFY(shown.contains(QLatin1String("<!--")));
        QVERIFY2(plain, "the question with a name of markup is shown as rich text");
    }

    // [review] a double click on a waiting row of the Web list (as the Protocol Networks tab's double click): the question,
    // not a silent nothing
    void doubleClickOnAWaitingRowAsks()
    {
        mockInsertServer(m_app.core, localIndex(QStringLiteral("home-dbl"), LocalAsk::AskBeforeOn));
        auto *page = m_app.mw->findChild<NetworksPage *>();
        QVERIFY(page);
        QVERIFY(page->selectSubTab(QStringLiteral("web")));
        NetworkTab *tab = page->tab(Net::Web);
        QVERIFY(tab);
        QTRY_VERIFY(tab->model()->indexOf(QStringLiteral("home-dbl")).isValid());
        const QModelIndex vi = tab->list()->mapFromSource(tab->model()->indexOf(QStringLiteral("home-dbl")));
        const QList<Asked> asked = questions([&] { emit tab->list()->rowActivated(vi); }, uint(QMessageBox::Yes), 800);
        QCOMPARE(asked.size(), 1);
        QCOMPARE(row(QStringLiteral("home-dbl")).state, ConnState::Connected);
    }

    // [review] a quit that begins while the question is open closes it: that is no answer of the user, nothing is stored
    // (the index is asked again at the next start)
    void aQuitIsNoAnswer()
    {
        bool shown = false;
        QTimer t;
        connect(&t, &QTimer::timeout, this, [&] {
            if (qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                shown = true;
                quit::begin();
            }
        });
        t.start(10);
        mockInsertServer(m_app.core, localIndex(QStringLiteral("home-quit")));
        QTRY_VERIFY_WITH_TIMEOUT(shown, 3000);
        QTest::qWait(300);
        t.stop();
        const LocalAsk after = row(QStringLiteral("home-quit")).localAsk;
        quit::resetForTest();
        QCOMPARE(after, LocalAsk::AskNow);
    }
};

// [mac-618] the application as the program sets it up (not QTEST_MAIN): with it every message box is Qt's own, also on macOS
int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstLocalIndexQuestion t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_local_index_question.moc"
