// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/networks/protocol_tab.h"

#include <QtWidgets/QHeaderView>
#include <QtWidgets/QMenu>

#include "mx/services.h"
#include "ui/dialogs/connection_test.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/fit_layout.h"
#include "ui/kit/fit_need.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/selection_menu.h"
#include "ui/kit/tips.h"
#include "ui/kit/widgets.h"
#include "ui/models/network_tree_model.h"
#include "ui/pages/networks/network_actions.h"
#include "ui/pages/networks/server_actions.h"
#include "ui/pages/networks_page.h"

namespace mx::ui {

namespace {
// the texts of 6.16, in the context they were translated in
struct ButtonText {
    const char *name, *text, *tip;
};
constexpr ButtonText kButtons[ProtocolTab::ButtonCount] = {
    {"btnSrvConnect", QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Connect"),
     QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Connect the selected network or server (nothing selected: every network)")},
    {"btnSrvDisconnect", QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Disconnect"),
     QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Disconnect the selected network or server (nothing selected: every network)")},
    {"btnSrvStop", QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Stop Attempts"),
     QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Stop trying to connect the selected network (it retries by itself otherwise)")},
    {"btnSrvAdd", QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Add"),
     QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Add an eD2k server by address and port")},
    {"btnSrvEdit", QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Edit"),
     QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Change the name, address or port of the selected server")},
    {"btnSrvRemove", QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Remove"),
     QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Remove the selected server from the list")},
    {"btnFindMet", QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Find .MET"),
     QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Download a fresh eD2k server list (server.met) from an address you choose")},
    {"btnImportMet", QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Import .MET"),
     QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Add the eD2k servers of a server.met file on this computer")},
    {"btnExportMet", QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Export .MET"),
     QT_TRANSLATE_NOOP("mx::ui::NetworksPage", "Save the eD2k server list as a server.met file, for another program or computer")},
};
constexpr int kWidths[ProtocolTab::ButtonCount] = {72, 72, 90, 60, 60, 60, 80, 80, 80};   // design pixels, as 6.16

QString keyOf(Net n, const QString &id) { return QStringLiteral("%1/%2").arg(int(n)).arg(id); }
} // namespace

ProtocolTab::ProtocolTab(NetworksPage *page, QWidget *parent) : QWidget(parent), m_page(page)
{
    setObjectName(QStringLiteral("protocolTab"));
    for (const ButtonText &t : kButtons) {
        auto *b = new PushButton(NetworksPage::tr(t.text), this);
        b->setObjectName(QString::fromLatin1(t.name));
        // [ui-g] what each button does (on the network or server selected in the list; nothing selected = all)
        b->setToolTip(NetworksPage::tr(t.tip));
        m_buttons << b;
    }
    for (int i = 0; i < ButtonCount; ++i)
        connect(m_buttons.at(i), &QPushButton::clicked, this, [this, i] { act(Button(i)); });
    // [diag-1] at the end of the row (UI_SPEC 8.11)
    m_connTest = new PushButton(NetworksPage::tr("Connection Test..."), this);
    m_connTest->setObjectName(QStringLiteral("btnConnectionTest2"));
    m_connTest->setToolTip(NetworksPage::tr("Check the ports, the router, port forwarding and why a download is slow"));
    connect(m_connTest, &QPushButton::clicked, this, [this] { ConnectionTestDialog::open(core(), m_page); });

    m_list = new MxListView(this);
    m_list->setObjectName(QStringLiteral("serverList"));
    m_list->setHeaderHidden(true);
    m_list->setSortingEnabled(false);
    m_list->setTreeMode(true);
    m_model = new NetworkTreeModel(core()->network(), m_page->servers(), this);
    m_list->setModel(m_model);
    m_list->header()->setStretchLastSection(true);
    m_list->setStateKey(core()->settings(), QStringLiteral("servers"));   // ui/columns/servers, as in 6.16
    // the servers and peers of a network are folded away until the user opens the network row (owner's request:
    // everything collapsed by default); a row the user opened stays open while its rows are read again
    connect(m_list, &MxListView::contextMenuAt, this, &ProtocolTab::showMenu);
    connect(m_list, &MxListView::deleteRequested, this, [this] { actions().remove(this, selected().servers); });   // [qa-1] Del
    connect(m_list, &MxListView::rowActivated, this, [this](const QModelIndex &vi) {
        const QModelIndex i = m_list->mapToSource(vi);
        if (m_model->isNetworkRow(i))
            core()->network()->connectNetwork(m_model->netAt(i));
        else
            actions().connectRows({m_model->rowAt(i)}, true);   // as a double click in the network's view
    });
    // the buttons follow the selection and the rows
    connect(m_list->selectionModel(), &QItemSelectionModel::selectionChanged, this, &ProtocolTab::enableButtons);
    connect(m_model, &QAbstractItemModel::dataChanged, this, &ProtocolTab::enableButtons);
    connect(m_model, &QAbstractItemModel::rowsRemoved, this, &ProtocolTab::enableButtons);
    connect(m_model, &QAbstractItemModel::modelReset, this, &ProtocolTab::enableButtons);
    connect(AddressPrivacy::instance(), &AddressPrivacy::changed, this, &ProtocolTab::enableButtons);
    enableButtons();
}

mx::Core *ProtocolTab::core() const { return m_page->core(); }

const ServerActions &ProtocolTab::actions() const { return m_page->actions(); }

void ProtocolTab::setShown(bool on) { m_model->setActive(on); }

void ProtocolTab::setReachNotes(const QList<ReachNote> &notes) { m_model->setReachNotes(notes); }

void ProtocolTab::saveState() { m_list->saveState(); }

ProtocolTab::Selection ProtocolTab::selection(const QModelIndexList &rows) const
{
    Selection s;
    for (const QModelIndex &i : rows) {
        const Net n = m_model->netAt(i);
        if (s.isEmpty()) s.first = n;
        if (m_model->isNetworkRow(i))
            s.nets << n;
        else
            s.servers << m_model->rowAt(i);
    }
    return s;
}

ProtocolTab::Selection ProtocolTab::selected() const { return selection(m_list->selectedSourceRows()); }

void ProtocolTab::connectSelection(const Selection &s, bool on)
{
    NetworkService *net = core()->network();
    if (s.isEmpty()) {   // nothing selected: every network
        if (on) net->connectAll(); else net->disconnectAll();
        return;
    }
    for (Net n : s.nets) {
        if (on) net->connectNetwork(n); else net->disconnectNetwork(n);
    }
    actions().connectRows(s.servers, on);
}

void ProtocolTab::add(const Selection &s)
{
    // as 6.16: always there; the window opens on the network of the selected row when that network can add, else on eD2k
    // (the window has the choice of the network)
    const Net n = !s.isEmpty() && networkActions(s.first).can(NetworkActions::Add) ? s.first : Net::ED2K;
    actions().add(this, n);
}

void ProtocolTab::act(Button b)
{
    const Selection s = selected();
    switch (b) {
    case Connect: connectSelection(s, true); break;
    case Disconnect: connectSelection(s, false); break;
    case StopAttempts:   // as Disconnect in the header of a network's view (tabs.md)
        if (!s.isEmpty()) core()->network()->disconnectNetwork(s.first);
        break;
    case Add: add(s); break;
    case Edit:
        if (s.count() == 1 && s.servers.size() == 1) actions().edit(this, s.servers.first());
        break;
    case Remove: actions().remove(this, s.servers); break;
    case FindMet: m_page->findList(); break;
    case ImportMet: m_page->importList(Net::ED2K); break;   // an .ed3knod file goes to ed3k (it says what it is)
    case ExportMet: m_page->exportList(); break;
    case ButtonCount: break;
    }
}

void ProtocolTab::enableButtons()
{
    using A = NetworkActions;
    const Selection s = selected();
    const bool hidden = hideAddresses();
    m_buttons.at(Connect)->setEnabled(s.isEmpty() || !s.nets.isEmpty() || ServerActions::any(A::ConnectRow, s.servers));
    m_buttons.at(Disconnect)->setEnabled(s.isEmpty() || !s.nets.isEmpty() || ServerActions::any(A::DisconnectRow, s.servers));
    m_buttons.at(StopAttempts)->setEnabled(!s.isEmpty());
    m_buttons.at(Add)->setEnabled(true);   // as 6.16 (add())
    // [rev2] the Edit window shows the address it changes: greyed while Hide Addresses is on, and the tip says why
    PushButton *edit = m_buttons.at(Edit);
    edit->setEnabled(s.count() == 1 && ServerActions::any(A::Edit, s.servers) && !hidden);
    const QString editTip = hidden ? ServerActions::hiddenWindowWords() : NetworksPage::tr(kButtons[Edit].tip);
    edit->setToolTip(editTip);
    edit->setStatusTip(editTip);
    // Web: a greyed Remove says why (the words of the network's view)
    PushButton *remove = m_buttons.at(Remove);
    const bool canRemove = ServerActions::any(A::Remove, s.servers);
    remove->setEnabled(canRemove);
    const QString why = canRemove ? QString() : ServerActions::removeWhyWords(s.servers);
    const QString removeTip = why.isEmpty() ? NetworksPage::tr(kButtons[Remove].tip) : why;
    remove->setToolTip(removeTip);
    remove->setStatusTip(removeTip);
    remove->setAccessibleDescription(why);
}

void ProtocolTab::showMenu(const QModelIndex &viewIndex, const QPoint &globalPos)
{
    using A = NetworkActions;
    const QModelIndex i = m_list->mapToSource(viewIndex);
    // [iss-3] the rows every entry acts on: the selection when the clicked row is part of it
    Selection s;
    if (i.isValid())
        s = selection(m_list->selectionModel()->isSelected(viewIndex.sibling(viewIndex.row(), 0)) ? m_list->selectedSourceRows()
                                                                                                 : QModelIndexList{i});
    const int count = s.count();
    NetworkService *net = core()->network();
    QStringList netKeys;
    bool allEnabled = true;
    for (Net n : std::as_const(s.nets)) {
        netKeys << keyOf(n, QString());
        allEnabled = allEnabled && net->isEnabled(n);
    }
    const auto keysOf = [&s](A::Action a) {
        QStringList l;
        for (const NetRow &r : std::as_const(s.servers))
            if (rowCan(r.server.net, a, r.server)) l << keyOf(r.server.net, r.id);
        return l;
    };

    auto *menu = new QMenu(this);
    menu->setObjectName(QStringLiteral("serverMenu"));
    menu->setAttribute(Qt::WA_DeleteOnClose);
    for (const bool on : {true, false}) {
        const QStringList keys = netKeys + keysOf(on ? A::ConnectRow : A::DisconnectRow);
        QAction *a = menu->addAction(on ? NetworksPage::tr("Connect") : NetworksPage::tr("Disconnect"), this,
                                     [this, s, on] { connectSelection(s, on); });
        a->setEnabled(!keys.isEmpty());
        selmenu::targets(a, keys);
    }
    menu->addSeparator();
    QAction *add = menu->addAction(NetworksPage::tr("Add"), this, [this, s] { this->add(s); });
    selmenu::notRows(add);
    // the row the menu was opened on, copied: it may change or go while the menu is open
    QAction *ed = menu->addAction(NetworksPage::tr("Edit"), this, [this, s] {
        if (s.count() == 1 && s.servers.size() == 1) actions().edit(this, s.servers.first());
    });
    ed->setEnabled(!keysOf(A::Edit).isEmpty() && !hideAddresses());   // [rev2] as the button
    if (hideAddresses()) {
        ed->setToolTip(ServerActions::hiddenWindowWords());
        ed->setStatusTip(ServerActions::hiddenWindowWords());
    }
    selmenu::oneRow(ed, count);
    const QStringList removeKeys = keysOf(A::Remove);
    QAction *rm = menu->addAction(NetworksPage::tr("Remove"), this, [this, s] { actions().remove(this, s.servers); });
    rm->setEnabled(!removeKeys.isEmpty());
    selmenu::targets(rm, removeKeys);
    if (!rm->isEnabled()) {   // Web: the reason of the greyed entry, as on the button
        if (const QString why = ServerActions::removeWhyWords(s.servers); !why.isEmpty()) {
            rm->setToolTip(why);
            rm->setStatusTip(why);
            menu->setToolTipsVisible(true);
        }
    }
    menu->addSeparator();
    if (!s.nets.isEmpty()) {
        // [iss-3] checked = every selected network is on; a click sets it for all of them
        QAction *en = menu->addAction(NetworksPage::tr("Enabled"));
        en->setCheckable(true);
        en->setChecked(allEnabled);
        const QList<Net> nets = s.nets;
        connect(en, &QAction::triggered, this, [net, nets, allEnabled] {
            for (Net x : nets) net->setEnabled(x, !allEnabled);
        });
        selmenu::targets(en, netKeys);
        menu->addSeparator();
    }
    // one server's messages, or on a network row everything the network's servers said
    const Net first = s.first;
    const QString id = s.servers.size() == 1 && s.nets.isEmpty() ? s.servers.first().id : QString();
    QAction *msgs = menu->addAction(NetworksPage::tr("View Server Messages"), this, [this, first, id] { m_page->viewServerMessages(first, id); });
    msgs->setEnabled(i.isValid() && networkActions(first).can(A::Messages));
    selmenu::oneRow(msgs, count);
    menu->addSeparator();
    selmenu::notRows(menu->addAction(NetworksPage::tr("Select All"), m_list, &QTreeView::selectAll));
    tips::explainMenu(menu);   // [ui-g] tool tips + status bar text of the entries
    menu->popup(globalPos);
}

void ProtocolTab::resizeEvent(QResizeEvent *)
{
    int x = 2;
    // [lang-2a] a translation: a button at least as wide as its text, the next one after it (English: the designed
    // widths, unchanged)
    bool grow = false;
    if (fit::autoFit())
        for (int i = 0; i < ButtonCount; ++i)
            grow = grow || buttonNeed(m_buttons.at(i)) > S(kWidths[i]);
    int px = S(x);
    for (int i = 0; i < ButtonCount; ++i) {
        if (i == FindMet) {
            x += 12;
            px += S(12);
        }
        const QRect r = SR(x, 4, kWidths[i], 21);
        const int w = grow ? qMax(r.width(), buttonNeed(m_buttons.at(i))) : r.width();
        m_buttons.at(i)->setGeometry(grow ? px : r.x(), r.y(), w, r.height());
        x += kWidths[i];
        px = m_buttons.at(i)->geometry().right() + 1;
    }
    // [diag-1] at the end of the row; right-aligned when the page is wider
    const int ctW = fit::autoFit() ? qMax(S(112), buttonNeed(m_connTest)) : S(112);
    const int ctX = qMax(grow ? px + S(12) : S(x + 12), width() - ctW - S(2));
    m_connTest->setGeometry(ctX, S(4), ctW, S(21));
    m_list->setGeometry(0, S(29), width(), height() - S(29));
}

} // namespace mx::ui
