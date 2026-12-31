// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/networks/local_indexes.h"

#include <QtCore/QEvent>
#include <QtCore/QMap>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QWidget>

#include "mx/map_limits.h"
#include "mx/services.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/plain_text.h"
#include "ui/kit/quit_guard.h"
#include "ui/models/server_model.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/networks_page.h"

namespace mx::ui {

namespace {
QString key(const ServerEntry &e) { return e.id + QLatin1Char('\n') + e.localAskKey; }
}

LocalIndexQuestion::LocalIndexQuestion(Core *core, QWidget *window) : QObject(window), m_core(core), m_window(window)
{
    m_timer.setSingleShot(true);
    m_timer.setInterval(300);
    connect(&m_timer, &QTimer::timeout, this, &LocalIndexQuestion::check);
    connect(core->network(), &NetworkService::serversChanged, this, [this](Net n) {
        if (n == Net::Web && !m_timer.isActive()) m_timer.start();
    });
    window->installEventFilter(this);
    m_timer.start();   // the indexes the core read at its start
}

bool LocalIndexQuestion::eventFilter(QObject *watched, QEvent *event)
{
    // shown, or no longer minimized: what waited for the window is asked now
    if (watched == m_window && (event->type() == QEvent::Show || event->type() == QEvent::WindowStateChange) && !m_timer.isActive())
        m_timer.start();
    return QObject::eventFilter(watched, event);
}

void LocalIndexQuestion::check()
{
    if (m_asking || !m_window || quit::begun()) return;
    if (!m_window->isVisible() || m_window->isMinimized()) return;   // its Show or state change starts the check again
    QList<ServerEntry> rows;
    for (const ServerEntry &e : m_core->network()->servers(Net::Web))
        if (e.localAsk == LocalAsk::AskNow && !e.localAskKey.isEmpty() && !m_asked.contains(key(e))) rows << e;
    if (rows.isEmpty()) return;
    // another window of OctoMX waits for an answer, or a menu is open: a moment later
    if (QApplication::activeModalWidget() || QApplication::activePopupWidget()) {
        m_timer.start(1000);
        return;
    }
    for (const ServerEntry &e : std::as_const(rows)) m_asked.insert(key(e));
    m_asking = true;
    const QPointer<LocalIndexQuestion> self(this);
    const Answer a = askAndAnswer(m_window, m_core->network(), rows);
    if (!self) return;
    m_asking = false;
    // [localidx-618] review: closed by a quit, not by the user: nothing was stored, and they are asked again (at the next
    // start: no question shows once a quit has begun)
    if (a == Answer::None)
        for (const ServerEntry &e : std::as_const(rows)) m_asked.remove(key(e));
    m_timer.start(300);   // what came while the question was open
}

QString LocalIndexQuestion::shownIndex(const ServerEntry &e)
{
    NetRow r;
    r.net = Net::Web;
    r.id = e.id;
    r.hasServer = true;
    r.server = ServerModel::shownServer(e);   // the name by the rule of the page (one line, mapText)
    const QString name = ServerModel::rowName(r);
    // [localidx-618] review: every place it sends requests to (request.url, details.url), so that two definitions of one
    // name are told apart and no device goes unnamed; each masked under Hide Addresses as the address of a row is
    // (ServerModel::rowAddress); at most 4, then "and N more"
    const QStringList hosts = e.localAskHost.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (hosts.isEmpty()) return name;
    QStringList shown;
    for (int i = 0; i < hosts.size() && i < 4; ++i) shown << oneLine(shownAddress(mapText(hosts.at(i))));
    if (hosts.size() > 4) shown << MapWords::tr("and %n more", nullptr, int(hosts.size()) - 4);
    return words::paren(name, words::listOf(shown));
}

QString LocalIndexQuestion::questionText(const QList<ServerEntry> &rows)
{
    const int n = int(rows.size());
    QStringList names, changed;
    for (int i = 0; i < n; ++i) {
        if (i < 10) names << shownIndex(rows.at(i));
        if (rows.at(i).localAskChanged && changed.size() < 10) changed << shownIndex(rows.at(i));
    }
    int changedCount = 0;
    for (const ServerEntry &e : rows) changedCount += e.localAskChanged ? 1 : 0;
    QStringList l;
    if (n == 1) {
        //: Web search indexes: the question before an index of the user's files is used whose requests all go to this
        //: computer or other devices of the user's home or office network (a router, a NAS). %1: the index's name and,
        //: in brackets, the address its requests go to
        l << tr("The search index %1 sends its requests to devices in your own network. Use it only if you made it or "
                "trust who did.").arg(names.first());
    } else {
        if (n > 10) names << MapWords::tr("and %n more", nullptr, n - 10);
        //: Web search indexes: the question before several indexes of the user's files are used whose requests all go to
        //: this computer or other devices of the user's home or office network. Their names follow, one a line
        l << tr("These search indexes send their requests to devices in your own network:") << names << QString();
        //: Web search indexes: the question about several indexes, after their names
        l << tr("Use them only if you made them or trust who did.");
    }
    // [localidx-618] review: an index the user had allowed whose definition changed since (another address, another
    // file of the same id): the question says so, it is no first question
    if (changedCount == 1) {
        //: Web search indexes, the question about indexes of the user's own network: one of them was allowed by the user
        //: before its definition file changed. %1: its name and, in brackets, the address its requests go to now
        l << QString() << tr("Changed since you allowed it: %1").arg(changed.first());
    } else if (changedCount > 1) {
        if (changedCount > 10) changed << MapWords::tr("and %n more", nullptr, changedCount - 10);
        //: Web search indexes, the question about indexes of the user's own network: these were allowed by the user before
        //: their definition files changed. Their names follow, one a line
        l << QString() << tr("Changed since you allowed them:") << changed;
    }
    l << QString();
    //: Web search indexes: the last line of the question about one index of the user's own network
    l << (n == 1 ? tr("Use this index?")
                 //: Web search indexes: the last line of the question about several indexes of the user's own network
                 : tr("Use these indexes?"));
    return l.join(QLatin1Char('\n'));
}

LocalIndexQuestion::Answer LocalIndexQuestion::ask(QWidget *parent, const QList<ServerEntry> &rows)
{
    if (rows.isEmpty() || quit::begun()) return Answer::None;
    QMessageBox box(QMessageBox::Warning, NetworksPage::tr("OctoMX"), questionText(rows), QMessageBox::Yes | QMessageBox::No, parent);
    box.setObjectName(QStringLiteral("localIndexQuestion"));
    box.setTextFormat(Qt::PlainText);   // [localidx-618] review: names from outside, also where the plain-text rule is not installed
    box.setDefaultButton(QMessageBox::No);   // the safe answer: Enter and Esc leave the indexes off
    box.setEscapeButton(QMessageBox::No);    // Esc and the window's close button answer no
    if (QAbstractButton *yes = box.button(QMessageBox::Yes))
        //: Web search indexes, the question about indexes of the user's own network: the tip of Yes
        yes->setToolTip(tr("Use in searches. OctoMX asks again only when a definition changes."));
    if (QAbstractButton *no = box.button(QMessageBox::No))
        //: Web search indexes, the question about indexes of the user's own network: the tip of No. "Switch On": the action
        //: of the Web list that switches an index on
        no->setToolTip(tr("Leave off. The definition files are kept, and Switch On asks again."));
    box.exec();
    // [localidx-618] review: a quit (logout, a signal) closes every window that waits (quit::begin()) without a button:
    // that is no answer of the user
    if (quit::begun() || !box.clickedButton()) return Answer::None;
    return box.clickedButton() == box.button(QMessageBox::Yes) ? Answer::Yes : Answer::No;
}

LocalIndexQuestion::Answer LocalIndexQuestion::askAndAnswer(QWidget *parent, NetworkService *s, const QList<ServerEntry> &rows)
{
    const Answer a = ask(parent, rows);
    if (a == Answer::None) return a;
    QMap<QString, QString> keyById;
    for (const ServerEntry &e : rows) keyById.insert(e.id, e.localAskKey);
    if (s && !keyById.isEmpty()) s->answerLocalIndexes(Net::Web, keyById, a == Answer::Yes);
    return a;
}

} // namespace mx::ui
