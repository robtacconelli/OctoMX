// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/networks/network_tab.h"

#include <QtCore/QSortFilterProxyModel>
#include <QtWidgets/QAbstractItemView>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtGui/QPainter>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QMenu>

#include "mx/map_limits.h"
#include "mx/i2p.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/dialogs/connection_test.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/draw.h"
#include "ui/kit/fit_need.h"
#include "ui/kit/list_view.h"
#include "ui/kit/plain_text.h"
#include "ui/kit/scale.h"
#include "ui/kit/selection_menu.h"
#include "ui/kit/tips.h"
#include "ui/kit/widgets.h"
#include "ui/main_window.h"
#include "ui/models/roles.h"
#include "ui/pages/maps/map_clock.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/server_actions.h"
#include "ui/pages/networks/server_source.h"
#include "ui/pages/networks_page.h"

namespace mx::ui {

// the colour of the network's state, as on its tab
class StateSquare : public QWidget {
public:
    using QWidget::QWidget;
    void setColor(const QColor &c)
    {
        if (m_color == c) return;
        m_color = c;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), m_color);
        draw::edge(&p, rect(), chrome::Text, chrome::Text);
    }

private:
    QColor m_color;
};

namespace {
// The state of I2P: its router's. The core reads a map of I2P only while I2P runs (NetworkManager's map source asks
// I2pStatus), so a map without a router to ask (the demo core has no router) stands for one that is ready.
I2pStatus i2pStatus(const NetworkService *s)
{
    if (const I2p *i = s->i2p()) return i->status();
    I2pStatus st;
    if (s->maps().contains(MapId::I2p)) {
        st.state = I2pStatus::Ready;
        st.text = MX_TT("Ready");
    }
    return st;
}

}

NetworkTab::NetworkTab(NetworksPage *page, const NetworkTabInfo &info, QWidget *parent)
    : QWidget(parent), m_page(page), m_info(info), m_can(networkActions(info.net))
{
    setObjectName(QStringLiteral("networkTab_") + key());
    const QString title = networkTabTitle(net());
    m_view = createNetworkView(net(), this);

    m_square = new StateSquare(this);
    m_state = new StaticText(QString(), this);
    m_state->setObjectName(QStringLiteral("networkState_") + key());
    if (net() != Net::Unknown) {   // I2P is switched on in its settings
        m_enabled = new QCheckBox(NetworksPage::tr("Enabled"), this);
        m_enabled->setObjectName(QStringLiteral("chkEnabled_") + key());
        //: Networks page, a network's tab: the tool tip of "Enabled". %1: "Kad"
        m_enabled->setToolTip(tr("Use %1. Switched off, it connects to nobody, also after a restart").arg(title));
        connect(m_enabled, &QCheckBox::clicked, this, [this](bool on) { core()->network()->setEnabled(net(), on); });
        m_connect = button("btnNetConnect", NetworksPage::tr("Connect"),
                           //: Networks page, a network's tab: the tool tip of "Connect". %1: "Kad"
                           tr("Connect to %1; it is switched on if it was off").arg(title));
        connect(m_connect, &QPushButton::clicked, this, [this] { core()->network()->connectNetwork(net()); });
        m_disconnect = button("btnNetDisconnect", NetworksPage::tr("Disconnect"),
                              //: Networks page, a network's tab: the tool tip of "Disconnect". %1: "Kad"
                              tr("Close the connections to %1, or stop trying to connect. It connects again when you press Connect or start OctoMX").arg(title));
        connect(m_disconnect, &QPushButton::clicked, this, [this] { core()->network()->disconnectNetwork(net()); });
    }
    //: Networks page, a network's tab: the button that opens the settings of this network
    m_settings = button("btnNetSettings", tr("Settings..."),
                        //: Networks page, a network's tab: the tool tip of "Settings...". %1: "Kad"
                        tr("Open the settings of %1").arg(title));
    connect(m_settings, &QPushButton::clicked, this, [this] { m_page->mainWindow()->openSettings(QString::fromLatin1(m_info.settingsPage)); });
    //: Networks page, a network's tab: keeps the map and the list as they are
    m_pause = button("btnMapPause", tr("Pause"), tr("Keep the picture and the list as they are now; press again to go on"));
    m_pause->setCheckable(true);
    m_pause->hide();
    connect(m_pause, &QPushButton::toggled, this, &NetworkTab::setPaused);

    using A = NetworkActions;
    if (m_can.can(A::ConnectRow)) {
        m_rowConnect = m_can.can(A::SwitchWords)
            //: Networks page, the Web tab: a button that lets the selected indexes be asked again
            ? button("btnSrvConnect", tr("Switch On"), tr("Use the selected indexes when you search"))
            //: Networks page, a network's tab: a button for the selected rows of its list
            : button("btnSrvConnect", tr("Connect Selected"), tr("Connect to the selected rows of the list now"));
        connect(m_rowConnect, &QPushButton::clicked, this, [this] { actions().connectRows(selectedRows(), true); });
        m_actions << m_rowConnect;
    }
    if (m_can.can(A::DisconnectRow)) {
        m_rowDisconnect = m_can.can(A::SwitchWords)
            //: Networks page, the Web tab: a button that keeps the selected indexes from being asked
            ? button("btnSrvDisconnect", tr("Switch Off"), tr("Do not ask the selected indexes when you search"))
            //: Networks page, a network's tab: a button for the selected rows of its list
            : button("btnSrvDisconnect", tr("Disconnect Selected"), tr("Close the connections to the selected rows of the list"));
        connect(m_rowDisconnect, &QPushButton::clicked, this, [this] { actions().connectRows(selectedRows(), false); });
        m_actions << m_rowDisconnect;
    }
    if (m_can.can(A::Add)) {
        auto *b = button("btnSrvAdd", NetworksPage::tr("Add"),
                         m_can.can(A::AddByLink)        ? tr("Add a node by its ed3k:node link")
                         : net() == Net::ED2K           ? NetworksPage::tr("Add an eD2k server by address and port")
                         : net() == Net::BitTorrent     ? tr("Add a DHT node by address and port, or a tracker for all public torrents by its address")
                                                        : tr("Add a node of this network by address and port"));
        connect(b, &QPushButton::clicked, this, &NetworkTab::addServer);
        m_actions << b;
    }
    if (m_can.can(A::Edit)) {
        m_edit = button("btnSrvEdit", NetworksPage::tr("Edit"), NetworksPage::tr("Change the name, address or port of the selected server"));
        connect(m_edit, &QPushButton::clicked, this, &NetworkTab::editServer);
        m_actions << m_edit;
    }
    if (m_can.can(A::Remove)) {
        m_remove = button("btnSrvRemove", NetworksPage::tr("Remove"), NetworksPage::tr("Remove the selected server from the list"));
        connect(m_remove, &QPushButton::clicked, this, &NetworkTab::removeServer);
        m_actions << m_remove;
    }
    if (m_can.can(A::FindList)) {
        auto *b = button("btnFindMet", NetworksPage::tr("Find .MET"),
                         NetworksPage::tr("Download a fresh eD2k server list (server.met) from an address you choose"));
        connect(b, &QPushButton::clicked, m_page, &NetworksPage::findList);
        m_actions << b;
    }
    if (m_can.can(A::ImportList)) {
        const bool ed3k = net() == Net::Ed3k;
        auto *b = ed3k ? button("btnImportNodes", tr("Import Nodes"), tr("Add the nodes of an .ed3knod file on this computer"))
                       : button("btnImportMet", NetworksPage::tr("Import .MET"), NetworksPage::tr("Add the eD2k servers of a server.met file on this computer"));
        connect(b, &QPushButton::clicked, this, [this] { m_page->importList(net()); });
        m_actions << b;
    }
    if (m_can.can(A::ExportList)) {
        auto *b = button("btnExportMet", NetworksPage::tr("Export .MET"),
                         NetworksPage::tr("Save the eD2k server list as a server.met file, for another program or computer"));
        connect(b, &QPushButton::clicked, m_page, &NetworksPage::exportList);
        m_actions << b;
    }
    // [diag-1] at the end of the row of buttons, as on the Other Protocol Networks tab of 6.13 (UI_SPEC 8.11)
    m_connTest = button("btnConnectionTest", NetworksPage::tr("Connection Test..."),
                        NetworksPage::tr("Check the ports, the router, port forwarding and why a download is slow"));
    connect(m_connTest, &QPushButton::clicked, this, [this] { ConnectionTestDialog::open(core(), m_page); });

    m_split = new ProportionalSplitter(Qt::Vertical, this);
    m_split->setObjectName(QStringLiteral("networkSplitter_") + key());
    m_list = new MxListView(m_split);
    m_list->setObjectName(QStringLiteral("serverList_") + key());
    m_list->setFilterEnabled(true);
    m_list->setPlainSelection(true);   // [maps-618] F-8
    m_list->setLastColumnRoom(S(4));   // [maps-618] F-13: the last numbers clear of the scroll bar
    m_model = new ServerModel(this);
    m_model->setNet(net());
    const QList<RowColumn> cols = m_view->columns();
    m_model->setColumns(cols);
    m_model->setNodeFilter([this](const MapNode &n) { return m_view->nodeHasRow(n); });
    m_proxy = new QSortFilterProxyModel(this);
    m_proxy->setSourceModel(m_model);
    m_proxy->setSortRole(SortRole);
    // a third click on a header takes the arrow away: the order in which the network reports them (ServerModel)
    m_list->header()->setSortIndicatorClearable(true);
    m_list->header()->setSortIndicator(-1, Qt::AscendingOrder);
    m_list->setModel(m_proxy);
    QList<int> widths, fill;
    for (int i = 0; i < cols.size(); ++i) {
        widths << cols.at(i).width;
        if (cols.at(i).fill) fill << i;
    }
    m_list->setDefaultColumnWidths(widths);
    if (!fill.isEmpty()) m_list->setFillColumns(fill);
    m_list->setStateKey(core()->settings(), QStringLiteral("network_") + key());
    m_list->setContentFit(true);   // [maps-618] B5: no column cuts its texts while another has room to spare
    m_list->setMinimumHeight(MxListView::headerHeightFor(m_list->header()->font()) + 5 * m_list->rowHeight() + S(4));
    m_split->addWidget(m_list);
    m_split->setCollapsible(0, false);

    connect(m_list, &MxListView::contextMenuAt, this, &NetworkTab::showMenu);
    if (m_can.can(A::Remove))
        connect(m_list, &MxListView::deleteRequested, this, &NetworkTab::removeServer);   // [qa-1] Del
    connect(m_list, &MxListView::rowActivated, this, [this](const QModelIndex &vi) {
        // [localidx-618] review: through the one way of Switch On (a Web index that waits for the user's yes asks first),
        // as the double click of the Protocol Networks tab
        actions().connectRows({m_model->rowAt(m_list->mapToSource(vi))}, true);
    });
    // the buttons follow the selection and the rows (enableButtons() after every merge, below)
    connect(m_list->selectionModel(), &QItemSelectionModel::selectionChanged, this, &NetworkTab::selectionChanged);

    connect(m_page->servers(), &ServerSource::changed, this, [this](Net n) {
        if (m_shown && !m_paused && (n == net() || n == Net::Unknown)) reloadServers();
    });
    connect(core()->network(), &NetworkService::networkMapChanged, this, [this](MapId m) {
        if (m_shown && !m_paused && m == mapId()) applyMap();
    });
    // [maps-618] a new value of the history every 10 seconds, also while the map stays the same: the charts follow it. Paused
    // or not on the screen nothing is drawn; Go On and showing the tab read the history again (watchMap)
    connect(core()->network(), &NetworkService::networkMapHistoryChanged, this, [this](MapId m) {
        if (m_shown && !m_paused && m == mapId()) applyHistory();
    });
    connect(core()->network(), &NetworkService::mapRunsForgotten, this, &NetworkTab::forgetRuns);
    connect(Colors::instance(), &Colors::changed, this, &NetworkTab::refreshState);
    enableButtons();
}

mx::Core *NetworkTab::core() const { return m_page->core(); }

PushButton *NetworkTab::button(const char *name, const QString &text, const QString &tip)
{
    auto *b = new PushButton(text, this);
    b->setObjectName(QString::fromLatin1(name) + QLatin1Char('_') + key());
    b->setToolTip(tip);
    return b;
}

// ------------------------------------------------------------------------------------ on the screen

void NetworkTab::setShown(bool on)
{
    if (m_shown == on)
        return;
    m_shown = on;
    if (!on) {
        watchMap(false);
        m_mapWords.clear();   // they were true of the map on the screen
        refreshState();
        return;
    }
    ensurePanes();
    if (!m_paused) {          // paused: the list and the picture stay as they were
        reloadServers();
        watchMap(true);
    }
    refreshState();
}

void NetworkTab::ensurePanes()
{
    // asked when the tab is opened: the core has its networks only after it started
    if (m_mapped || !core()->network()->maps().contains(mapId()))
        return;
    m_mapped = true;
    m_pause->show();
    m_panes = m_view->createPanes(m_split);
    if (!m_panes) {           // a map without a picture (HTTP): its nodes are the rows
        layoutAll();
        return;
    }
    for (MxListView *l : m_panes->findChildren<MxListView *>()) l->setPlainSelection(true);   // [maps-618] F-8: the run lists
    m_split->insertWidget(0, m_panes);
    m_split->setCollapsible(0, true);
    m_split->setCollapsible(1, false);
    m_split->setStretchFactor(0, 3);
    m_split->setStretchFactor(1, 2);
    m_panes->show();
    const QByteArray st = core()->settings()->value(keys::ui::splitterKey(m_split->objectName())).toByteArray();
    if (st.isEmpty() || !m_split->restoreState(st))
        m_split->setSizes({S(300), S(200)});
    connect(m_split, &QSplitter::splitterMoved, this, &NetworkTab::saveState);
    layoutAll();
}

void NetworkTab::saveState()
{
    m_list->saveState();
    if (m_panes)
        core()->settings()->setValue(keys::ui::splitterKey(m_split->objectName()), m_split->saveState());
}

void NetworkTab::reloadServers()
{
    m_model->setServers(m_page->servers()->servers(net()));
    enableButtons();
}

// the map is read while the tab is on the screen, has a map and is not paused; the page owns what the core watches
void NetworkTab::watchMap(bool on)
{
    if (!m_mapped)
        return;
    const int before = m_mapsShown;
    m_page->watchMap(mapId(), on);
    if (on && m_mapsShown == before)   // the core had nothing new: the map it keeps
        applyMap();
}

void NetworkTab::setPaused(bool on)
{
    m_paused = on;
    //: Networks page, a network's tab: the Pause button while it is pressed
    m_pause->setText(on ? tr("Go On") : tr("Pause"));
    m_view->setPausedAt(on ? mapclock::wall() : 0);   // [maps-2] every age on the tab stands still (map_clock.h, the rule)
    if (!m_shown)
        return;
    if (!on)
        reloadServers();
    watchMap(!on);
}

void NetworkTab::applyMap()
{
    NetworkService *s = core()->network();
    showMap(s->networkMap(mapId()), s->mapHistory(mapId()));
}

// [maps-618] the history again, with the map on the screen (the core said when the map changed); no map yet: both are read
void NetworkTab::applyHistory()
{
    if (!m_mapped || !m_view->hasMap()) {
        applyMap();
        return;
    }
    const NetworkMap shown = m_view->map();
    showMap(shown, core()->network()->mapHistory(mapId()));
}

// the sentence of the frame (network_view.h): what the network's state says in place of its picture
QString NetworkTab::frameSentence() const
{
    NetworkService *s = core()->network();
    const bool off = net() == Net::Unknown ? i2pStatus(s).state == I2pStatus::Off : !s->isEnabled(net());
    //: Networks page, in place of a network's map. %1: "Kad"
    return off ? tr("%1 is switched off.").arg(net() == Net::Unknown ? QStringLiteral("I2P") : netName(net())) : QString();
}

void NetworkTab::showMap(const NetworkMap &map, const MapHistory &history)
{
    if (!m_mapped)
        return;
    ++m_mapsShown;
    m_model->setNodes(map.nodes);
    m_view->present(frameSentence(), map, history);
    m_mapWords = m_view->headerWords(map);
    refreshState();
    enableButtons();
}

// ------------------------------------------------------------------------------------------- header

void NetworkTab::setReachNote(const ReachNote &note)
{
    m_reach = note;
    refreshState();
}

QString NetworkTab::stateText() const { return m_state->text(); }

NetworkTab::State NetworkTab::stateOf(NetworkService *s, Net n, const ReachNote &reach)
{
    State st;
    if (n == Net::Unknown) {
        const I2pStatus i = i2pStatus(s);
        st.state = i.state == I2pStatus::Ready ? ConnState::Connected : i.state == I2pStatus::Starting ? ConnState::Connecting
                 : i.state == I2pStatus::Error ? ConnState::Error : ConnState::Disabled;
        st.text = coreText(i.text);
        return st;
    }
    const NetworkStatus ns = s->status(n);
    const bool on = s->isEnabled(n);
    st.state = on ? ns.state : ConnState::Disabled;
    st.text = ServerSource::of(s)->withoutNetworkAddresses(n, ServerModel::networkStateText(ns, on, reach.rowWords));
    if (on && ns.state == ConnState::Connected)
        st.tip = coreText(reach.tip);
    return st;
}

void NetworkTab::refreshState()
{
    NetworkService *s = core()->network();
    const State st = stateOf(s, net(), m_reach);
    QString text = st.text;
    if (m_shown && st.state == ConnState::Connected && !m_mapWords.isEmpty())
        text += QStringLiteral(", ") + m_page->servers()->withoutNetworkAddresses(net(), m_mapWords);
    if (m_enabled) {
        const bool on = s->isEnabled(net());
        const ConnState now = s->status(net()).state;
        const bool up = on && (now == ConnState::Connected || now == ConnState::Connecting);
        m_enabled->setChecked(on);
        m_connect->setEnabled(!up);
        m_disconnect->setEnabled(up);
    }
    m_color = ServerModel::stateColor(st.state);
    m_square->setColor(m_color);
    m_state->setText(text);
    m_state->setToolTip(st.tip.isEmpty() ? text : text + QLatin1Char('\n') + st.tip);
}

// [maps-618] F-1: what the privacy switch changes acts through Pause. A live tab on the screen reads the core's map again; a
// paused tab, or one that is not on the screen, shows the map it holds again at once: the same map at the same frozen
// instant, so nothing else moves, but every word, tip and list is made again with the addresses hidden or shown
void NetworkTab::redraw()
{
    refreshState();
    enableButtons();    // [rev2] Edit follows Hide Addresses at once
    m_view->redraw();   // [maps-3] the canvases again; an equal map is shown again too
    if (m_shown && !m_paused) applyMap();
    else if (m_mapped && m_view->hasMap()) showMap(m_view->map(), m_view->history());
    // [maps-618] F-7: every list of the tab is painted again (their cells are made when painted)
    for (QAbstractItemView *v : findChildren<QAbstractItemView *>()) v->viewport()->update();
}

// [maps-618] F-2: the user cleared the search history. The map this tab holds loses its runs (the searches and their words)
// at once, paused or not, on the screen or not; a paused tab keeps the rest of its frozen picture
void NetworkTab::forgetRuns()
{
    if (!m_mapped || !m_view->hasMap() || m_view->map().runs.isEmpty()) return;
    NetworkMap m = m_view->map();
    m.runs.clear();
    showMap(m, m_view->history());
}

void NetworkTab::resizeEvent(QResizeEvent *) { layoutAll(); }

void NetworkTab::layoutAll()
{
    // the header, from the right: a button is at least as wide as its text
    int x = width() - S(2);
    auto put = [&](PushButton *b, int design) {
        if (!b || b->isHidden()) return;
        const int w = qMax(S(design), buttonNeed(b));
        x -= w;
        b->setGeometry(x, S(4), w, S(21));
        x -= S(2);
    };
    put(m_pause, 60);
    put(m_settings, 76);
    put(m_disconnect, 76);
    put(m_connect, 76);
    if (m_enabled) {
        const int w = m_enabled->sizeHint().width() + S(4);
        x -= w + S(4);
        m_enabled->setGeometry(x, S(6), w, S(16));
    }
    m_square->setGeometry(S(6), S(9), S(11), S(11));
    m_state->setGeometry(S(22), S(8), qMax(0, x - S(22) - S(6)), S(14));
    // the second row from the left, Connection Test at its right end (on a row of its own when there is no room)
    int y = S(29);
    int bx = S(2);
    for (PushButton *b : std::as_const(m_actions)) {
        const int w = qMax(S(60), buttonNeed(b) + S(8));
        if (bx > S(2) && bx + w > width() - S(2)) {   // a long translation in a narrow window
            bx = S(2);
            y += S(23);
        }
        b->setGeometry(bx, y, w, S(21));
        bx += w;
    }
    const int tw = qMax(S(112), buttonNeed(m_connTest));
    if (bx > S(2) && bx + S(12) + tw > width() - S(2)) {
        bx = S(2);
        y += S(23);
    }
    m_connTest->setGeometry(qMax(bx + (bx > S(2) ? S(12) : 0), width() - tw - S(2)), y, tw, S(21));
    y += S(25);
    m_split->setGeometry(0, y, width(), qMax(0, height() - y));
}

// --------------------------------------------------------------------------------------------- list

QList<NetRow> NetworkTab::selectedRows() const
{
    QList<NetRow> l;
    for (const QModelIndex &i : m_list->selectedSourceRows())
        l << m_model->rowAt(i);
    return l;
}

void NetworkTab::enableButtons()
{
    ++m_buttonRefreshes;
    using A = NetworkActions;
    bool connect = false, disconnect = false, edit = false, remove = false;
    int count = 0;
    const QList<NetRow> &rows = m_model->rows();
    for (const QModelIndex &i : m_list->selectedSourceRows()) {
        ++count;
        const NetRow &r = rows.at(i.row());
        if (!r.hasServer)
            continue;
        connect = connect || rowCan(net(), A::ConnectRow, r.server);
        disconnect = disconnect || rowCan(net(), A::DisconnectRow, r.server);
        edit = edit || rowCan(net(), A::Edit, r.server);
        remove = remove || rowCan(net(), A::Remove, r.server);
    }
    if (m_rowConnect) m_rowConnect->setEnabled(connect);
    if (m_rowDisconnect) m_rowDisconnect->setEnabled(disconnect);
    if (m_edit) {
        // [rev2] the Edit window shows the address it changes: greyed while Hide Addresses is on, and the tip says why
        m_edit->setEnabled(count == 1 && edit && !hideAddresses());
        const QString tip = hideAddresses() ? ServerActions::hiddenWindowWords() : NetworksPage::tr("Change the name, address or port of the selected server");
        m_edit->setToolTip(tip);
        m_edit->setStatusTip(tip);
    }
    if (m_remove) {
        m_remove->setEnabled(remove);
        // [maps-3] Web: a greyed Remove says why; the classic tip otherwise. [maps-618] the true reason of the row
        // (removeReasonWords), the same in the status tip and for a screen reader
        if (net() == Net::Web) {
            const QString why = count > 0 && !remove ? ServerActions::removeWhyWords(selectedRows()) : QString();
            const QString tip = why.isEmpty() ? NetworksPage::tr("Remove the selected server from the list") : why;
            m_remove->setToolTip(tip);
            m_remove->setStatusTip(tip);
            m_remove->setAccessibleDescription(why);
        }
    }
}

void NetworkTab::selectionChanged()
{
    enableButtons();
    const QModelIndexList sel = m_list->selectedSourceRows();
    m_view->showSelection(sel.size() == 1 ? m_model->rows().at(sel.first().row()).id : QString());
}

void NetworkTab::selectNode(const QString &id)
{
    const QModelIndex i = id.isEmpty() ? QModelIndex() : m_list->mapFromSource(m_model->indexOf(id));
    if (i.isValid())
        m_list->selectRow(i);
    else
        m_list->clearSelection();
}

void NetworkTab::goToNode(const QString &id)
{
    selectNode(id);
    m_list->setFocus(Qt::OtherFocusReason);
}

void NetworkTab::showNodeMenu(const QString &id, const QPoint &globalPos)
{
    selectNode(id);
    popup(id.isEmpty() ? QList<NetRow>() : selectedRows(), globalPos);
}

void NetworkTab::showMenu(const QModelIndex &viewIndex, const QPoint &globalPos)
{
    // [iss-3] the rows every entry acts on: the selection when the clicked row is part of it
    QList<NetRow> rows;
    if (viewIndex.isValid())
        rows = m_list->selectionModel()->isSelected(viewIndex.sibling(viewIndex.row(), 0)) ? selectedRows()
                                                                                        : QList<NetRow>{m_model->rowAt(m_list->mapToSource(viewIndex))};
    popup(rows, globalPos);
}

void NetworkTab::popup(const QList<NetRow> &rows, const QPoint &globalPos)
{
    using A = NetworkActions;
    const int count = int(rows.size());
    auto keysOf = [&](A::Action a) {
        QStringList l;
        for (const NetRow &r : rows)
            if (r.hasServer && rowCan(net(), a, r.server)) l << r.id;
        return l;
    };
    auto *menu = new QMenu(this);
    menu->setObjectName(QStringLiteral("serverMenu"));
    menu->setAttribute(Qt::WA_DeleteOnClose);
    auto forRows = [&](A::Action a, const QString &text, auto slot) {
        const QStringList keys = keysOf(a);
        QAction *act = menu->addAction(text, this, slot);
        act->setEnabled(!keys.isEmpty());
        selmenu::targets(act, keys);
        return act;
    };
    const bool words = m_can.can(A::SwitchWords);
    if (m_can.can(A::ConnectRow))
        forRows(A::ConnectRow, words ? tr("Switch On") : NetworksPage::tr("Connect"), [this, rows] { actions().connectRows(rows, true); });
    if (m_can.can(A::DisconnectRow))
        forRows(A::DisconnectRow, words ? tr("Switch Off") : NetworksPage::tr("Disconnect"), [this, rows] { actions().connectRows(rows, false); });
    menu->addSeparator();
    if (m_can.can(A::Add))
        selmenu::notRows(menu->addAction(NetworksPage::tr("Add"), this, &NetworkTab::addServer));
    if (m_can.can(A::Edit)) {
        // the row the menu was opened on, copied: it may change or go while the menu is open
        QAction *ed = menu->addAction(NetworksPage::tr("Edit"), this, [this, rows] { if (rows.size() == 1) actions().edit(this, rows.first()); });
        ed->setEnabled(!keysOf(A::Edit).isEmpty() && !hideAddresses());   // [rev2] as the button
        if (hideAddresses()) {
            ed->setToolTip(ServerActions::hiddenWindowWords());
            ed->setStatusTip(ServerActions::hiddenWindowWords());
        }
        selmenu::oneRow(ed, count);
    }
    if (m_can.can(A::Remove)) {
        QAction *rm = forRows(A::Remove, NetworksPage::tr("Remove"), [this, rows] { actions().remove(this, rows); });
        if (net() == Net::Web && !rm->isEnabled() && count > 0) {   // [maps-3] the reason of the greyed entry, as on the button
            rm->setToolTip(ServerActions::removeWhyWords(rows));
            rm->setStatusTip(rm->toolTip());
            menu->setToolTipsVisible(true);
        }
    }
    menu->addSeparator();
    if (m_can.can(A::Messages)) {
        // one server's messages, or beside the rows (or on a node) everything the network's servers said
        const QString id = count == 1 && rows.first().hasServer ? rows.first().id : QString();
        QAction *msgs = menu->addAction(NetworksPage::tr("View Server Messages"), this, [this, id] { m_page->viewServerMessages(net(), id); });
        if (count == 0) selmenu::notRows(msgs);
        else selmenu::oneRow(msgs, count);
        menu->addSeparator();
    }
    if (count > 0) {
        QStringList ids, addresses;
        for (const NetRow &r : rows) {
            const QString a = r.hasServer ? r.server.address : r.node.address;
            if (a.isEmpty()) continue;
            ids << r.id;
            addresses << a;
        }
        //: Networks page, the menu of a network's list: copies the addresses of the rows
        QAction *copy = menu->addAction(tr("Copy Address"), this, [addresses] { QGuiApplication::clipboard()->setText(addresses.join(QLatin1Char('\n'))); });
        copy->setEnabled(!ids.isEmpty() && !hideAddresses());
        if (hideAddresses()) {   // [rev2] the greyed entry says why
            copy->setToolTip(ServerActions::hiddenWindowWords());
            copy->setStatusTip(ServerActions::hiddenWindowWords());
        }
        selmenu::targets(copy, ids);
        m_view->extendMenu(menu, rows);
        menu->addSeparator();
    }
    //: Networks page, the menu of a network's list: a switch for the whole page
    QAction *hide = menu->addAction(tr("Hide Addresses"));
    hide->setCheckable(true);
    hide->setChecked(hideAddresses());
    hide->setToolTip(tr("Show no address and no ID on the Networks page, for a picture you want to show others"));
    connect(hide, &QAction::triggered, m_page, &NetworksPage::setAddressesHidden);
    selmenu::notRows(hide);
    selmenu::notRows(menu->addAction(NetworksPage::tr("Select All"), m_list, &QTreeView::selectAll));
    tips::explainMenu(menu);   // [ui-g] tool tips + status bar text of the entries
    menu->popup(globalPos);
}

// --------------------------------------------------------------------------------- add, edit, remove

const ServerActions &NetworkTab::actions() const { return m_page->actions(); }

void NetworkTab::addServer() { actions().add(this, net()); }

void NetworkTab::editServer()
{
    const QList<NetRow> rows = selectedRows();
    if (rows.size() == 1) actions().edit(this, rows.first());
}

void NetworkTab::removeServer() { actions().remove(this, selectedRows()); }

} // namespace mx::ui
