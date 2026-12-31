// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/networks/server_actions.h"

#include <QtWidgets/QMessageBox>

#include "mx/ed3k_links.h"
#include "mx/map_limits.h"
#include "mx/services.h"
#include "ui/dialogs/simple_dialogs.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/plain_text.h"
#include "ui/kit/quit_guard.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/networks/local_indexes.h"
#include "ui/pages/networks/server_source.h"
#include "ui/pages/networks_page.h"

namespace mx::ui {

namespace {
// the networks a server can be added to by its address, with their usual port (the network combo of ServerDialog)
QList<ServerDialog::Choice> addressNetworks()
{
    QList<ServerDialog::Choice> l;
    for (const NetworkTabInfo &t : networkTabs()) {
        const NetworkActions can = networkActions(t.net);
        if (can.can(NetworkActions::Add) && !can.can(NetworkActions::AddByLink))
            l << ServerDialog::Choice{t.net, networkTabTitle(t.net), can.defaultPort};
    }
    return l;
}

bool allOf(const QList<NetRow> &rows, Net n)
{
    for (const NetRow &r : rows)
        if (r.server.net != n) return false;
    return !rows.isEmpty();
}

// [6.17] the name of an index's file, on one line. An index the user installed is often in a file named after its host
// ("torrent-index.example.json"): while Hide Addresses is on it follows the rule of a name (the question still says
// that a file is deleted)
QString shownFile(const ServerEntry &e) { return withoutAddressesInName(oneLine(e.removeFile), {e.address}); }

// the rows of a selection by network, in the order of the tree of Protocol Networks (NetworkService::networks)
QList<QList<NetRow>> byNetwork(const QList<NetworkStatus> &order, const QList<NetRow> &rows)
{
    QList<Net> nets;
    for (const NetworkStatus &s : order) nets << s.net;
    for (const NetRow &r : rows)
        if (!nets.contains(r.server.net)) nets << r.server.net;   // a network the tree does not list: after the others
    QList<QList<NetRow>> l;
    for (Net n : std::as_const(nets)) {
        QList<NetRow> of;
        for (const NetRow &r : rows)
            if (r.server.net == n) of << r;
        if (!of.isEmpty()) l << of;
    }
    return l;
}
} // namespace

NetRow ServerActions::serverRow(const ServerEntry &e)
{
    NetRow r;
    r.net = e.net;
    r.id = e.id;
    r.hasServer = true;
    r.server = e;
    return r;
}

bool ServerActions::any(NetworkActions::Action a, const QList<NetRow> &rows)
{
    for (const NetRow &r : rows)
        if (r.hasServer && rowCan(r.server.net, a, r.server)) return true;
    return false;
}

void ServerActions::connectRows(const QList<NetRow> &rows, bool on) const
{
    NetworkService *s = m_page->core()->network();
    // [localidx-618] Web: an index of the user's own network that waits for a yes (never answered, or answered no) is
    // switched on only after the question, one for all of them; No leaves them off, the other rows are switched on
    QSet<QString> leftOff;
    if (quit::begun()) return;   // [localidx-618] review: nothing is switched during a quit
    if (on) {
        QList<ServerEntry> ask;
        for (const NetRow &r : rows)
            if (r.hasServer && r.server.net == Net::Web && r.server.localAsk != LocalAsk::None && rowCan(Net::Web, NetworkActions::ConnectRow, r.server))
                ask << r.server;
        if (!ask.isEmpty() && LocalIndexQuestion::askAndAnswer(m_page->window(), s, ask) != LocalIndexQuestion::Answer::Yes)
            for (const ServerEntry &e : std::as_const(ask)) leftOff.insert(e.id);
        if (quit::begun()) return;   // the question was closed by a quit: the other rows stay as they are too
    }
    for (const NetRow &r : rows) {
        const Net n = r.server.net;
        if (!r.hasServer || !rowCan(n, on ? NetworkActions::ConnectRow : NetworkActions::DisconnectRow, r.server))
            continue;
        if (n == Net::Web && leftOff.contains(r.server.id))
            continue;
        if (on) s->connectServer(n, r.server.id);
        else s->disconnectServer(n, r.server.id);
    }
}

// ------------------------------------------------------------------------------------------------ add

void ServerActions::add(QWidget *parent, Net n) const
{
    const bool byLink = networkActions(n).can(NetworkActions::AddByLink);
    //: Networks page: the title of the window that adds a node to a network. %1: "Kad"
    const QString addTo = tr("Add to %1").arg(networkTabTitle(n));
    ServerDialog dlg(n == Net::ED2K ? NetworksPage::tr("Add Server") : addTo, parent);
    if (byLink)
        dlg.setByLink();
    else
        dlg.setNetworks(addressNetworks(), n);   // [6.13] the network can be another one
    while (dlg.exec() == QDialog::Accepted && !dlg.address().isEmpty()) {
        if (byLink && !isEd3kNodeLink(dlg.address())) {   // the window comes back with what was typed
            // [rev2] the link names an address: not repeated while Hide Addresses is on
            if (hideAddresses())
                QMessageBox::warning(parent, NetworksPage::tr("OctoMX"),
                                     //: Networks page, the ed3k tab: the link the user typed is none (said while Hide Addresses
                                     //: is on, without the link: it names an address)
                                     tr("This is not an ed3k node link OctoMX can use."));
            else
                QMessageBox::warning(parent, NetworksPage::tr("OctoMX"),
                                     //: Networks page, the ed3k tab: the link the user typed is none. %1: the link (100 characters at most)
                                     tr("Not an ed3k node link OctoMX can use: %1").arg(mapText(dlg.address()).left(100)));
            continue;
        }
        m_page->core()->network()->addServer(byLink ? n : dlg.network(), dlg.address(), dlg.name());
        // [maps-618] ed3k: the plugin refuses a node the network cannot use (this computer, an address of another network)
        // and only writes it in the log; with no row of that node now, a window says so (as a refused Remove on Web)
        if (byLink && !hasNodeOfLink(dlg.address()))
            QMessageBox::warning(parent, NetworksPage::tr("OctoMX"),
                                 //: Networks page, the ed3k tab: a window after Add Link when the network refused the node
                                 tr("The node was not added. The reason is in the log file (logs/octomx.log in your profile)."));
        return;
    }
}

// [maps-618] a row of the node an ed3k node link names ("ed3k:node?id=<32 hex digits>&ep=..."): the row's id is its node id
bool ServerActions::hasNodeOfLink(const QString &link) const
{
    QString id;
    for (const QString &item : link.trimmed().mid(10).split(QLatin1Char('&')))
        if (item.startsWith(QLatin1String("id="), Qt::CaseInsensitive)) id = item.mid(3);
    if (id.isEmpty()) return false;
    for (const ServerEntry &e : m_page->servers()->readNow(Net::Ed3k))
        if (e.id.compare(id, Qt::CaseInsensitive) == 0) return true;
    return false;
}

// ----------------------------------------------------------------------------------------------- edit

void ServerActions::edit(QWidget *parent, const NetRow &row) const
{
    const Net n = row.server.net;
    // [rev2] not while Hide Addresses is on: the window shows the address (the button and the menu entry are greyed)
    if (!row.hasServer || !rowCan(n, NetworkActions::Edit, row.server) || hideAddresses())
        return;
    const ServerEntry &e = row.server;
    ServerDialog dlg(NetworksPage::tr("Edit Server"), parent);
    dlg.setNetworks(addressNetworks(), n);
    dlg.setAddress(e.address);
    dlg.setName(e.name);
    if (dlg.exec() != QDialog::Accepted || dlg.address().isEmpty())
        return;
    NetworkService *s = m_page->core()->network();
    if (dlg.network() != n) {   // [6.13] moved to another network: a new entry there
        s->removeServer(n, e.id);
        s->addServer(dlg.network(), dlg.address(), dlg.name());
    } else if (!s->editServer(n, e.id, dlg.address(), dlg.name())) {
        QMessageBox::warning(parent, NetworksPage::tr("OctoMX"), NetworksPage::tr("The server %1 is no longer in the list.").arg(shownAddress(e.address)));
    }
}

// --------------------------------------------------------------------------------------------- remove

QString ServerActions::removeQuestion(const QList<NetRow> &victims, int leftOut)
{
    const int n = int(victims.size());
    // [maps-3] Web: an index the user installed is a file of its own, and Remove deletes it for good: the question says so
    // (the other networks keep the released questions). [maps-618] it names what goes: the index and its file, or the
    // names of up to 10 indexes; and how many of the selection stay
    if (allOf(victims, Net::Web)) {
        QString q;
        const QString file = n == 1 ? shownFile(victims.first().server) : QString();
        if (n == 1 && !file.isEmpty()) {
            //: Networks page, the Web tab: the question before Remove of one search index. %1: its name, %2: its file's
            //: name. "Deleted": from the disk for good, not to the recycle bin
            q = tr("Remove the index %1? Its file %2 is deleted.").arg(ServerModel::rowName(victims.first()), file);
        } else if (n == 1) {
            //: Networks page, the Web tab: the question before Remove of one search index. %1: its name. "Deleted": from
            //: the disk for good, not to the recycle bin
            q = tr("Remove the index %1? Its definition file is deleted.").arg(ServerModel::rowName(victims.first()));
        } else {
            //: Networks page, the Web tab: the question before Remove of several search indexes; their names follow, one
            //: a line. "Deleted": from the disk for good, not to the recycle bin
            QStringList l{tr("Remove these %n indexes? Their files are deleted:", nullptr, n)};
            for (int i = 0; i < n && i < 10; ++i) l << ServerModel::rowName(victims.at(i));
            if (n > 10) l << MapWords::tr("and %n more", nullptr, n - 10);
            q = l.join(QLatin1Char('\n'));
        }
        if (leftOut > 0)
            //: Networks page, the Web tab: after the question before Remove: selected indexes Remove cannot take
            q += QStringLiteral("\n\n") + tr("%n of the selected indexes cannot be removed here and stay in the list.", nullptr, leftOut);
        return q;
    }
    return n == 1 ? NetworksPage::tr("Remove the server %1?").arg(ServerModel::rowName(victims.first()))
                  : NetworksPage::tr("Remove these %n servers?", nullptr, n);
}

void ServerActions::remove(QWidget *parent, const QList<NetRow> &rows) const
{
    // copies: the rows may change while the question is open
    QList<NetRow> victims, stay;
    for (const NetRow &r : rows)
        if (r.hasServer) (rowCan(r.server.net, NetworkActions::Remove, r.server) ? victims : stay) << r;
    if (victims.isEmpty()) {
        // [maps-618] Web: nothing of the selection can go: no question, the reason (as the greyed button says it)
        if (const QString why = removeWhyWords(stay); !why.isEmpty())
            QMessageBox::information(parent, NetworksPage::tr("OctoMX"), why);
        return;
    }
    // [6.17] a selection across networks (the tree of Protocol Networks) is asked network by network, in the tree's
    // order, each with its network's own question (Web's names the file that is deleted and what stays): nothing of a
    // network goes before its question was answered, and Cancel stops the questions that follow (what was confirmed
    // before is gone). The name as the row says it (an address while Hide Addresses is on is hidden here too). Rows
    // that cannot go stay: Web's question counts them, the others count only what goes
    NetworkService *s = m_page->core()->network();
    const QList<NetworkStatus> order = s->networks();
    const QList<QList<NetRow>> stayOf = byNetwork(order, stay);
    for (const QList<NetRow> &of : byNetwork(order, victims)) {
        const Net n = of.first().server.net;
        int leftOut = 0;
        for (const QList<NetRow> &l : stayOf)
            if (l.first().server.net == n) leftOut = int(l.size());
        if (QMessageBox::question(parent, NetworksPage::tr("OctoMX"), removeQuestion(of, leftOut), QMessageBox::Ok | QMessageBox::Cancel) != QMessageBox::Ok)
            return;
        for (const NetRow &r : of) s->removeServer(n, r.server.id);
        if (n == Net::Web) tellRefusedRemoves(parent, of);
    }
}

// [maps-618] Web: the plugin decides again when Remove is pressed; a row still there was refused or its file could not be
// deleted, and the row says why at once (ServerEntry::removeReason): a window says so, not only Server Messages
void ServerActions::tellRefusedRemoves(QWidget *parent, const QList<NetRow> &victims) const
{
    QStringList failed;
    const QList<ServerEntry> now = m_page->servers()->readNow(Net::Web);
    for (const NetRow &r : victims) {
        for (const ServerEntry &e : now)
            if (e.id == r.server.id) {
                NetRow left = r;
                left.server = e;   // [rev2] its outside texts by the rule of mapText (ServerSource)
                const QString why = removeReasonWords(left.server);
                //: Networks page, the Web tab: a window after Remove: this search index is still in the list. %1: its name
                const QString head = tr("The index %1 was not removed.").arg(ServerModel::rowName(left));
                failed << (why.isEmpty() ? head : head + QLatin1Char(' ') + why);
                break;
            }
    }
    if (!failed.isEmpty()) QMessageBox::warning(parent, NetworksPage::tr("OctoMX"), failed.join(QStringLiteral("\n\n")));
}

QString ServerActions::hiddenWindowWords()
{
    //: Networks page: the tool tip of a greyed Edit or Copy Address while the switch "Hide Addresses" (the menu of a
    //: network's list) is on
    return tr("Not while Hide Addresses is on: it would show the address.");
}

QString ServerActions::builtInIndexWords()
{
    //: Networks page, the Web tab: why Remove is greyed for the selected search indexes. A built-in index comes with
    //: OctoMX; "switched off" as the Switch Off button of the tab
    return tr("A built-in index can only be switched off.");
}

QString ServerActions::removeReasonWords(const ServerEntry &e)
{
    // the file is the user's own name for it, without its folder, on one line; [6.17] while Hide Addresses is on by the
    // rule of a name (it is often named after the index's host). The system's words may name the file: as free text
    const QString file = shownFile(e);
    const auto yours = [](const QString &why) {
        //: Networks page, the Web tab: after the reason why Remove cannot take a search index the user's own file
        //: defines: what the user can do. "OctoMX's profile folder": as the program calls it elsewhere
        return why + QLatin1Char(' ') + tr("Remove here deletes only a file that holds one index alone. Edit or delete this "
                                           "file yourself: it is with your index definitions in OctoMX's profile folder.");
    };
    switch (e.removeReason) {
    case RemoveReason::Removable: return QString();
    case RemoveReason::None: return e.isStatic ? QString() : builtInIndexWords();   // a writer that says no reason
    case RemoveReason::BuiltIn: return builtInIndexWords();
    case RemoveReason::BuiltInChangedByAFile:
        //: Networks page, the Web tab: why Remove cannot take a built-in index that a file of the user changes. %1: the file's name
        return yours(tr("This built-in index is changed by your file %1. It can only be switched off; without that file "
                        "it is the built-in index again.").arg(file));
    case RemoveReason::SharesItsFile:
        //: Networks page, the Web tab: why Remove cannot take this search index. %1: the name of its file
        return yours(tr("Its file %1 holds other indexes too.").arg(file));
    case RemoveReason::FileHoldsMore:
        //: Networks page, the Web tab: why Remove cannot take this search index: its file has more in it than the index
        //: (a note, another entry, or the same index written twice). %1: the file's name
        return yours(tr("Its file %1 holds more than this index, or this index twice.").arg(file));
    case RemoveReason::InTwoFiles:
        //: Networks page, the Web tab: why Remove cannot take this search index. %1: the name of the first of the files
        return yours(tr("It is defined in more than one of your files (the first is %1).").arg(file));
    case RemoveReason::InMainFile:
        //: Networks page, the Web tab: why Remove cannot take this search index. %1: the file's name ("providers.json")
        return yours(tr("It is defined in %1, the file of several indexes.").arg(file.isEmpty() ? QStringLiteral("providers.json") : file));
    case RemoveReason::NotAPlainFile:
        //: Networks page, the Web tab: why Remove cannot take this search index: a link may point anywhere, so OctoMX
        //: deletes nothing through it. %1: the file's name
        return yours(tr("Its file %1 or the folder of your index definitions is a link, so OctoMX does not delete it.").arg(file));
    case RemoveReason::Gone:
        //: Networks page, the Web tab: why Remove cannot take this search index: its file was deleted or moved meanwhile
        return tr("Its file is no longer there.");
    case RemoveReason::DeleteFailed:
        //: Networks page, the Web tab: Remove was pressed and the file could not be deleted. %1: the file's name, %2:
        //: the reason in the words of the system ("Permission denied")
        return tr("Its file %1 could not be deleted: %2").arg(file, withoutAddressesInText(withoutAddresses(oneLine(e.removeError), {e.removeFile})));
    }
    return QString();
}

QString ServerActions::removeWhyWords(const QList<NetRow> &rows)
{
    for (const NetRow &r : rows) {
        if (!r.hasServer || r.server.net != Net::Web || rowCan(Net::Web, NetworkActions::Remove, r.server)) continue;
        const QString why = removeReasonWords(r.server);
        if (why.isEmpty()) continue;
        return rows.size() > 1 ? words::colon(ServerModel::rowName(r), why) : why;
    }
    return QString();
}

} // namespace mx::ui
