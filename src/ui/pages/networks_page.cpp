// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/kit/core_text.h"
#include "ui/pages/networks_page.h"

#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QTextStream>
#include <QtCore/QTimer>
#include <QtGui/QPainter>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QStackedWidget>

#include "mx/i2p.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/dialogs/server_messages.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/draw.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/widgets.h"
#include "ui/main_window.h"
#include "ui/models/server_model.h"
#include "ui/pages/chat_page.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/maps/view_octomx.h"
#include "ui/pages/networks/network_maps_tab.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks/overview_tab.h"
#include "ui/pages/networks/protocol_tab.h"
#include "ui/pages/networks/server_source.h"

namespace mx::ui {

// ------------------------------------------------------------------------------ StatusIndicator

StatusIndicator::StatusIndicator(QWidget *parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("statusIndicator"));
    setFixedSize(SS(32, 56));
    connect(Colors::instance(), &Colors::changed, this, qOverload<>(&QWidget::update));
}

void StatusIndicator::setState(int s)
{
    if (m_state == s)
        return;
    m_state = s;
    update();
}

void StatusIndicator::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), color(keys::colors::StatusLedOff));
    // lamp 24×13, inset 4 px from the sides; traffic-light positions (green at the bottom)
    const int lampH = S(13);
    int y = height() - S(4) - lampH;                     // green
    QColor c = color(keys::colors::StatusLedOn);
    if (m_state == 1) {
        y = (height() - lampH) / 2;
        c = color(ckeys::StatusLedConnecting);
    } else if (m_state == 0) {
        y = S(4);
        c = color(ckeys::StatusLedError);
    }
    const QRect lamp(S(4), y, width() - S(8), lampH);
    p.fillRect(lamp, c);
    draw::edge(&p, lamp, c.darker(200), c.darker(200));
}

// --------------------------------------------------------------------------------- NetworksPage

namespace {
// the names of the tabs, from the left (scripts, the setting ui/networksTab)
const char *const kTopNames[] = {"overview", "protocol", "maps"};
QString topName(int index) { return QString::fromLatin1(kTopNames[qBound(0, index, 2)]); }
} // namespace

NetworksPage::NetworksPage(mx::Core *core, MainWindow *mw, QWidget *parent)
    : Page(QStringLiteral("networks"), tr("Networks"), core, mw, parent),
      m_servers(ServerSource::of(core->network())), m_actions(this)
{
    m_strip = new TabStrip(this);
    m_strip->setObjectName(QStringLiteral("networksTabs"));
    m_strip->setStretch(true);
    m_stack = new QStackedWidget(this);
    m_overview = new OverviewTab(this, m_stack);
    m_protocol = new ProtocolTab(this, m_stack);
    for (const NetworkTabInfo &info : networkTabs())
        m_tabs << TabSlot{info};
    m_maps = new NetworkMapsTab(networkTabs(), m_stack);
    m_stack->addWidget(m_overview);
    m_stack->addWidget(m_protocol);
    m_stack->addWidget(m_maps);
    //: Networks page: the first tab, the state of all networks
    m_strip->addTab(tr("Overview"));
    m_strip->tabButton(OverviewTop)->setObjectName(QStringLiteral("subtab_overview"));
    m_strip->tabButton(OverviewTop)->setToolTip(tr("The state of all networks, your screen name and the connection type"));
    //: Networks page, tab: one list of all networks and their servers
    m_strip->addTab(tr("Protocol Networks"));
    m_strip->tabButton(ProtocolTop)->setObjectName(QStringLiteral("subtab_protocol"));
    m_strip->tabButton(ProtocolTop)->setToolTip(tr("BitTorrent, eD2k, Kad, Gnutella, Soulseek and web indexes: their state and the eD2k servers"));
    //: Networks page, tab: one view for each network, with its map
    m_strip->addTab(tr("Network Maps"));
    m_strip->tabButton(MapsTop)->setObjectName(QStringLiteral("subtab_maps"));
    //: Networks page: the tool tip of the tab "Network Maps"
    m_strip->tabButton(MapsTop)->setToolTip(tr("One network at a time: its state, its servers or users and its map"));
    // the squares from the start: the chooser measures its rows with them (TabStrip::rowsFor), at the first resize
    for (int i = 0; i < m_tabs.size(); ++i)
        showState(i);
    // the tab and the network are kept by name; a name that is none (any more) is Overview, and the first network
    NetworkChooser *chooser = m_maps->chooser();
    const QString chosen = core->settings()->s(keys::ui::NetworksMap);
    for (int i = 0; i < m_tabs.size(); ++i)
        if (chosen == QLatin1String(m_tabs.at(i).info.key)) chooser->setCurrent(i);
    if (chooser->current() < 0) chooser->setCurrent(0);
    connect(chooser, &NetworkChooser::currentChanged, this, [this](int i) {
        showChosen(i);
        this->core()->settings()->setValue(keys::ui::NetworksMap, QString::fromLatin1(m_tabs.at(i).info.key));
        showCurrent();
        emit statusChanged();
    });
    connect(m_strip, &TabStrip::currentChanged, this, [this](int i) {
        showTop(i);
        this->core()->settings()->setValue(keys::ui::NetworksTab, topName(i));
        showCurrent();
        emit statusChanged();
    });
    if (!selectSubTab(core->settings()->s(keys::ui::NetworksTab)))
        m_strip->setCurrentIndex(OverviewTop);
    connect(m_overview, &OverviewTab::openNetwork, this, &NetworksPage::openNetwork);
    connect(AddressPrivacy::instance(), &AddressPrivacy::changed, this, &NetworksPage::addressesShownOrHidden);

    NetworkService *net = core->network();
    connect(net, &NetworkService::overallChanged, this, &NetworksPage::refreshStatus);
    connect(net, &NetworkService::networkChanged, this, &NetworksPage::refreshStatus);
    connect(net, &NetworkService::summaryChanged, this, &NetworksPage::statusChanged);
    // [fw-ui] whether others can reach each network: asked at most once a second, also when the Connection Test learns more
    m_reachTimer = new QTimer(this);
    m_reachTimer->setSingleShot(true);
    m_reachTimer->setInterval(1000);
    connect(m_reachTimer, &QTimer::timeout, this, [this] {
        if (m_reachDirty) refreshReach();
    });
    if (core->diagnostics())
        connect(core->diagnostics(), &DiagnosticsService::reportChanged, this, &NetworksPage::refreshReach);
    connect(core->settings(), &Settings::changed, this, [this](const QString &key, const QVariant &) {
        if (key == keys::identity::PrimaryConnection) emit statusChanged();
    });
    connect(Colors::instance(), &Colors::changed, this, &NetworksPage::refreshStatus);
    refreshStatus();
}

QString NetworksPage::tabName(const QString &name) const
{
    const QString n = name.trimmed().toLower();
    bool number = false;
    const int at = n.toInt(&number);
    if (number)
        return at >= OverviewTop && at <= MapsTop ? topName(at) : QString();
    if (n == QLatin1String("wpn") || n == QLatin1String("winmx"))   // [ren-1] the sub-tab of 6.13 and its legacy name
        return topName(OverviewTop);
    if (n == QLatin1String("other") || n == QLatin1String("opennap"))   // the names of the tab of 6.16
        return topName(ProtocolTop);
    for (int i = OverviewTop; i <= MapsTop; ++i)
        if (n == topName(i)) return n;
    for (const TabSlot &t : m_tabs)
        if (n == QLatin1String(t.info.key)) return n;
    return QString();
}

bool NetworksPage::selectSubTab(const QString &name)
{
    const QString n = tabName(name);
    for (int i = OverviewTop; i <= MapsTop; ++i)
        if (n == topName(i)) m_strip->setCurrentIndex(i);
    for (const TabSlot &t : std::as_const(m_tabs))
        if (n == QLatin1String(t.info.key)) openNetwork(t.info.net);
    return !n.isEmpty();
}

NetworksPage::Top NetworksPage::currentTop() const
{
    const int i = m_strip->currentIndex();
    return i == ProtocolTop ? ProtocolTop : i == MapsTop ? MapsTop : OverviewTop;
}

QString NetworksPage::currentTab() const
{
    switch (currentTop()) {
    case ProtocolTop: return QStringLiteral("protocol");
    case MapsTop: return QString::fromLatin1(m_tabs.at(qMax(0, m_maps->chooser()->current())).info.key);
    case OverviewTop: break;
    }
    return QStringLiteral("overview");
}

void NetworksPage::openNetwork(Net n)
{
    for (int i = 0; i < m_tabs.size(); ++i)
        if (m_tabs.at(i).info.net == n) {
            m_maps->chooser()->setCurrent(i);   // shown at once when Network Maps is on the screen already
            m_strip->setCurrentIndex(MapsTop);
            return;
        }
}

bool NetworksPage::hasTab(Net n) const
{
    for (const TabSlot &t : m_tabs)
        if (t.info.net == n) return true;
    return false;
}

NetworkTab *NetworksPage::tab(Net n)
{
    for (TabSlot &t : m_tabs) {
        if (t.info.net != n)
            continue;
        if (!t.tab) {
            t.tab = new NetworkTab(this, t.info, m_maps);
            m_maps->addView(t.tab);
            connectRequests(t.tab);
            t.tab->setReachNote(reachNote(n));
        }
        return t.tab;
    }
    return nullptr;
}

void NetworksPage::connectRequests(NetworkTab *t)
{
    // [maps-3] what the OctoMX tab asks of the window (view_octomx.h)
    OctomxRequests *r = octomxRequests(t->view());
    MainWindow *w = mainWindow();
    if (!r || !w) return;
    connect(r, &OctomxRequests::browse, w, &MainWindow::openBrowse);
    connect(r, &OctomxRequests::message, w, &MainWindow::openPrivateMessage);
    connect(r, &OctomxRequests::whois, w, &MainWindow::openWhois);
    connect(r, &OctomxRequests::enterRoom, w, [w](const QString &roomId, const QString &shownName, bool joined) {
        auto *chat = qobject_cast<ChatPage *>(w->page(QStringLiteral("chat")));
        if (!chat) return;
        chat->join(roomId, shownName);   // fronts the room when it is open there
        if (joined) w->showPage(QStringLiteral("chat"));
    });
}

MxListView *NetworksPage::networkList() const { return m_overview->list(); }

MxListView *NetworksPage::serverList(Net n)
{
    const NetworkTab *t = tab(n);
    return t ? t->list() : nullptr;
}

MxListView *NetworksPage::protocolList() const { return m_protocol->list(); }

void NetworksPage::showTop(int index)
{
    m_stack->setCurrentIndex(qBound(0, index, int(MapsTop)));
    if (index == MapsTop)
        showChosen(m_maps->chooser()->current());   // built the first time Network Maps is shown
}

void NetworksPage::showChosen(int index)
{
    if (index >= 0 && index < m_tabs.size() && currentTop() == MapsTop)
        m_maps->showView(tab(m_tabs.at(index).info.net));
}

// only the tab on the screen fills its list and has its map read; of a hidden or minimised window none does
void NetworksPage::showCurrent()
{
    m_protocol->setShown(m_onScreen && currentTop() == ProtocolTop);
    const int cur = m_onScreen && currentTop() == MapsTop ? m_maps->chooser()->current() : -1;
    for (int i = 0; i < m_tabs.size(); ++i)
        if (i != cur && m_tabs.at(i).tab) m_tabs.at(i).tab->setShown(false);
    if (cur >= 0 && cur < m_tabs.size()) tab(m_tabs.at(cur).info.net)->setShown(true);
}

void NetworksPage::watchMap(MapId m, bool on)
{
    const QSet<MapId> before = m_watched;
    if (on) m_watched.insert(m);
    else m_watched.remove(m);
    if (m_watched != before)
        core()->network()->watchMaps(m_watched);
}

void NetworksPage::showEvent(QShowEvent *e)
{
    Page::showEvent(e);
    m_onScreen = true;
    if (m_statusStale)
        refreshStatus();
    showCurrent();
}

void NetworksPage::hideEvent(QHideEvent *e)
{
    Page::hideEvent(e);
    m_onScreen = false;
    showCurrent();
}

void NetworksPage::refreshI2p()
{
    I2p *i2p = core()->network()->i2p();   // the core makes it when it starts
    if (i2p)
        connect(i2p, &I2p::changed, this, &NetworksPage::refreshI2p, Qt::UniqueConnection);
    if (!isVisible()) {   // [iss-7] hidden: once when it is shown again
        m_statusStale = true;
        return;
    }
    m_overview->setI2pText(tr("I2P: %1").arg(i2p ? coreText(i2p->status().text) : tr("Off")));   // [lang-1] review 3: through coreText
    for (int i = 0; i < m_tabs.size(); ++i)
        if (m_tabs.at(i).info.net == Net::Unknown) showState(i);
}

void NetworksPage::resizeEvent(QResizeEvent *)
{
    // the strip at page y = 5, the three tabs share its width
    m_strip->setGeometry(S(2), S(5), width() - S(4), S(21));
    const int top = S(26);
    m_stack->setGeometry(0, top, width(), qMax(0, height() - top));
}

void NetworksPage::saveState()
{
    m_overview->saveState();
    m_protocol->saveState();
    for (const TabSlot &t : std::as_const(m_tabs))
        if (t.tab) t.tab->saveState();
    core()->settings()->setValue(keys::ui::NetworksTab, topName(currentTop()));
}

void NetworksPage::setAddressesHidden(bool on)
{
    core()->settings()->setValue(keys::ui::NetworkMapHideAddresses, on);   // AddressPrivacy tells the page
}

void NetworksPage::addressesShownOrHidden()
{
    for (const TabSlot &t : std::as_const(m_tabs))
        if (t.tab) t.tab->redraw();
    applyReach();                            // the states and their tool tips, which can name a server
}

void NetworksPage::refreshStatus()
{
    // [iss-7] every status report of every network came here, also while another page is shown (the
    // status bar of a hidden page is not shown, the lamp and texts are not seen): only a mark now,
    // the refresh runs once when the page is shown again (showEvent)
    if (!isVisible()) {
        m_statusStale = true;
        return;
    }
    m_statusStale = false;
    ++m_statusRefreshes;
    refreshI2p();
    readReach();      // [fw-ui] whether others can reach each network, at most once a second
    applyReach();     // Overview and the state of every tab, once
    emit statusChanged();
}

void NetworksPage::refreshReach()
{
    if (!isVisible()) {   // [iss-7] as the status: once when the page is shown again
        m_statusStale = true;
        return;
    }
    if (readReach())
        applyReach();
}

bool NetworksPage::readReach()
{
    if (m_reachTimer->isActive()) {
        m_reachDirty = true;
        return false;
    }
    m_reachDirty = false;
    m_reachTimer->start();
    DiagnosticsService *d = core()->diagnostics();
    m_reachNotes = d ? d->reachNotes() : QList<ReachNote>();
    return true;
}

ReachNote NetworksPage::reachNote(Net n) const
{
    for (const ReachNote &r : m_reachNotes)
        if (r.net == n) return r;
    return {};
}

void NetworksPage::applyReach()
{
    m_overview->refreshStatus(m_reachNotes);
    m_protocol->setReachNotes(m_reachNotes);
    for (int i = 0; i < m_tabs.size(); ++i)
        showState(i);
}

void NetworksPage::showState(int slot)
{
    const TabSlot &t = m_tabs.at(slot);
    const ReachNote note = reachNote(t.info.net);
    if (t.tab)
        t.tab->setReachNote(note);
    // the strip says the state without the words of a map: those are true only of the map on the screen
    const NetworkTab::State st = NetworkTab::stateOf(core()->network(), t.info.net, note);
    //: Networks page, the tool tip of a network's tab. %1: "Kad", %2: its state ("Connected: 40 contacts")
    m_maps->chooser()->setState(slot, ServerModel::stateColor(st.state), tr("%1: %2").arg(networkTabTitle(t.info.net), st.text));
}

QStringList NetworksPage::statusFields() const
{
    NetworkService *net = core()->network();
    const ConnState s = net->overallState();
    if (s == ConnState::Connecting)
        return {tr("Connecting...")};
    if (s != ConnState::Connected)
        return {tr("Offline")};
    if (!core()->settings()->b(keys::identity::PrimaryConnection))
        return {tr("Online")};
    // primary: Online · <P> Primary Connections · <S> Incoming Secondary Connections · <n> / <n> SPPM
    const NetworkSummary sum = net->summary();
    return {tr("Online"), tr("%n Primary Connection(s)", nullptr, sum.primary),
            // the original's label; what it counts here (peers of transfers) is in its tool tip, statusFieldTips()
            tr("%n Incoming Secondary Connection(s)", nullptr, sum.secondary),   // [ui-e] engine-4: NetworkSummary::secondary
            tr("%1 / %2 SPPM").arg(sum.searchesPerMinute).arg(sum.searchesPerMinute)};
}

QStringList NetworksPage::statusFieldTips() const
{
    // [fw-ui] the field of the peers of transfers (the third one of the primary status line)
    if (statusFields().size() < 4)
        return {};
    return {QString(), QString(),
            //: the tool tip of the status bar field "%n Incoming Secondary Connections"
            tr("Peers you exchange file data with now: sources of your downloads (connected or waiting in their queue) and "
               "users downloading from you. Most of them are connections OctoMX opened, so the number does not show that "
               "others can reach you."),
            QString()};
}

void NetworksPage::findList()
{
    // "Find .MET": the URL the eD2k plugin downloads its server list from
    Settings *s = core()->settings();
    bool ok = false;
    const QString url = QInputDialog::getText(this, tr("Find .MET"), tr("Download the eD2k server list from this address:"),
                                              QLineEdit::Normal, s->s(keys::ed2k::ServerListUrl), &ok);
    if (ok)
        s->setValue(keys::ed2k::ServerListUrl, url.trimmed());
}

void NetworksPage::importList(Net n)
{
    // eD2k: binary server.met (also gzip'ed), "host:port name" text lists and ed2k://|server| links; [ed3k-1] an ed3k node
    // list (.ed3knod) says what it is in its first bytes, and the eD2k button of 6.13 took those too. ed3k: node lists
    const bool ed3kTab = n == Net::Ed3k;
    const QString title = ed3kTab ? NetworkTab::tr("Import Nodes") : tr("Import .MET");
    const QString path = s_importHook ? s_importHook(this)
                       : QFileDialog::getOpenFileName(this, title, QString(),
                                                      ed3kTab ? tr("ed3k node lists (*.ed3knod);;All files (*)")
                                                              : tr("Server and node lists (*.met *.met.gz *.txt *.dat *.ed3knod);;All files (*)"));
    if (path.isEmpty())
        return;
    QFile head(path);
    const bool ed3kNodes = ed3kTab || (head.open(QIODevice::ReadOnly) && head.read(7) == "ed3knod");
    head.close();
    const int count = core()->network()->importServerList(ed3kNodes ? Net::Ed3k : Net::ED2K, path);
    const QString msg = ed3kNodes ? (count < 0 ? tr("%1 is not an ed3k node list OctoMX can use.").arg(QFileInfo(path).fileName())
                                               : tr("%n ed3k node(s) imported.", nullptr, count))   // [ed3k-12]
                      : count < 0 ? tr("%1 is not a server list OctoMX can read.").arg(QFileInfo(path).fileName())
                                  : tr("%n server(s) imported.", nullptr, count);   // [qa-2] no "(s)"
    if (s_importHook)
        m_lastImportMessage = msg;
    else
        QMessageBox::information(this, title, msg);
}

std::function<QString(QWidget *)> NetworksPage::s_importHook;

void NetworksPage::viewServerMessages(Net n, const QString &serverId)
{
    const QString key = netName(n) + QLatin1Char('|') + serverId;
    if (ServerMessagesWindow *w = m_msgWindows.value(key)) {
        w->show();
        w->raise();
        w->activateWindow();
        return;
    }
    auto *w = new ServerMessagesWindow(core(), n, serverId, mainWindow());
    m_msgWindows.insert(key, w);
    connect(w, &QObject::destroyed, this, [this, key] { m_msgWindows.remove(key); });
    w->show();
}

void NetworksPage::exportList()
{
    const QString path = s_exportHook ? s_exportHook(this)
                                      : QFileDialog::getSaveFileName(this, tr("Export .MET"), QStringLiteral("servers.txt"),
                                                                     tr("Text server list (*.txt)"));
    if (path.isEmpty())
        return;
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    QTextStream ts(&f);
    // as 6.16: the user's list as the core holds it (names as they are, not as the screen shows them), for another
    // program or computer
    for (const ServerEntry &e : m_servers->raw(Net::ED2K))
        ts << e.address << ' ' << e.name << '\n';
}

std::function<QString(QWidget *)> NetworksPage::s_exportHook;

} // namespace mx::ui
