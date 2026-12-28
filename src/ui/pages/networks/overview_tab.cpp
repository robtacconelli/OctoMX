// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/networks/overview_tab.h"

#include <QtGui/QKeyEvent>
#include <QtGui/QMouseEvent>
#include <QtGui/QPainter>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMenu>
#include <QtWidgets/QRadioButton>

#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/dialogs/connection_test.h"
#include "ui/dialogs/simple_dialogs.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/fit_layout.h"
#include "ui/kit/fit_need.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/selection_menu.h"
#include "ui/kit/theme.h"
#include "ui/kit/tips.h"
#include "ui/kit/widgets.h"
#include "ui/main_window.h"
#include "ui/models/network_list_model.h"
#include "ui/pages/networks/network_actions.h"
#include "ui/pages/networks_page.h"

namespace mx::ui {

namespace {
constexpr int kColW = 476;      // the content column of the OctoMX Peer Network tab of 6.13 (UI_SPEC 3.1.1)
constexpr int kColMinW = 379;   // the narrowest column beside the list of networks: both buttons, the screen name, Change
                                // and the radios whole (more where a wide font or a translation needs it: relayout())
constexpr int kBoxLead = 19;    // what SwitchDelegate draws in front of a name: 2 + 13 + 3 of boxRect(), 1 for the scale

// The box in front of a network's name: Qt::CheckStateRole of NetworkListModel's first column. It behaves as the check
// box of Settings (and as QStyledItemDelegate's): a click on the box, not on the rest of the row, switches the network
// when the button is let go, as does Space; a press or a double click on the box selects and opens nothing, so a double
// click on it is two clicks (MxListView asks the delegate before it takes a double click as activation).
class SwitchDelegate : public MxItemDelegate {
public:
    using MxItemDelegate::MxItemDelegate;

    static QRect boxRect(const QRect &cell)
    {
        const int s = S(13);
        return QRect(cell.left() + S(2), cell.top() + (cell.height() - s) / 2, s, s);
    }

    void paint(QPainter *p, const QStyleOptionViewItem &opt, const QModelIndex &idx) const override
    {
        const QVariant check = idx.data(Qt::CheckStateRole);
        if (!check.isValid()) {
            MxItemDelegate::paint(p, opt, idx);
            return;
        }
        const QRect b = boxRect(opt.rect);
        const QColor c = color(keys::colors::ListText);
        const int w = uiLine();
        p->save();
        p->fillRect(b, c);
        p->fillRect(b.adjusted(w, w, -w, -w), color(keys::colors::ListBackground));
        if (check.toInt() == Qt::Checked) {
            p->setRenderHint(QPainter::Antialiasing, true);
            p->setPen(QPen(c, S(2)));
            const QPointF o = b.topLeft();
            p->drawPolyline(QPolygonF({o + QPointF(S(3), S(6)), o + QPointF(S(5.5), S(9)), o + QPointF(S(10), S(3))}));
        }
        p->restore();
        QStyleOptionViewItem rest = opt;
        rest.rect.setLeft(b.right() + 1 + S(3));
        MxItemDelegate::paint(p, rest, idx);
    }

    bool editorEvent(QEvent *e, QAbstractItemModel *model, const QStyleOptionViewItem &opt, const QModelIndex &idx) override
    {
        const QModelIndex box = idx.siblingAtColumn(NetworkListModel::Network);
        if (!(box.flags() & Qt::ItemIsUserCheckable))
            return false;
        switch (e->type()) {
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease:
        case QEvent::MouseButtonDblClick: {
            const auto *me = static_cast<QMouseEvent *>(e);
            if (me->button() != Qt::LeftButton || idx.column() != NetworkListModel::Network
                || !boxRect(opt.rect).contains(me->position().toPoint()))
                return false;
            if (e->type() != QEvent::MouseButtonRelease)
                return true;   // eaten: the release switches
            break;
        }
        case QEvent::KeyPress: {
            const int key = static_cast<QKeyEvent *>(e)->key();
            if (key != Qt::Key_Space && key != Qt::Key_Select)
                return false;
            break;
        }
        default:
            return false;
        }
        const bool on = box.data(Qt::CheckStateRole).toInt() == Qt::Checked;
        return model->setData(box, on ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole);
    }
};
}

// Most texts were on the page itself before 6.14: NetworksPage::tr() keeps their translations.
OverviewTab::OverviewTab(NetworksPage *page, QWidget *parent) : QWidget(parent), m_page(page)
{
    setObjectName(QStringLiteral("networksOverview"));
    m_connect = new PushButton(NetworksPage::tr("Connect"), this);
    m_connect->setObjectName(QStringLiteral("btnConnect"));
    m_connect->setToolTip(NetworksPage::tr("Connect to every network that is switched on in Settings (OctoMX, BitTorrent, eD2k, Kad, Gnutella, Soulseek, web indexes)"));
    connect(m_connect, &QPushButton::clicked, this, [this] { core()->network()->connectAll(); });
    m_disconnect = new PushButton(NetworksPage::tr("Disconnect"), this);
    m_disconnect->setObjectName(QStringLiteral("btnDisconnect"));
    m_disconnect->setToolTip(NetworksPage::tr("Close the connections to all networks; transfers stop until you connect again"));
    connect(m_disconnect, &QPushButton::clicked, this, [this] { core()->network()->disconnectAll(); });

    m_statusBox = new QGroupBox(NetworksPage::tr("Connection Status"), this);
    m_statusBox->setObjectName(QStringLiteral("groupConnectionStatus"));
    m_lamp = new StatusIndicator(m_statusBox);
    m_headline = new QLabel(m_statusBox);
    m_headline->setObjectName(QStringLiteral("statusHeadline"));
    m_headline->setFont(largeFont());   // the headline is ~10 pt bold in the original WinMX
    connect(Fonts::instance(), &Fonts::changed, m_headline, [this] { m_headline->setFont(largeFont()); });
    m_detail = new StaticText(QString(), m_statusBox);
    m_detail->setObjectName(QStringLiteral("statusDetail"));
    m_i2p = new StaticText(QString(), m_statusBox);
    m_i2p->setObjectName(QStringLiteral("statusI2p"));
    m_i2p->setToolTip(NetworksPage::tr("I2P hides your address from the other users of a torrent or of the OctoMX network, if you switch it on in Settings > I2P"));
    // [diag-1] in the Connection Status box, below the detail text, right (UI_SPEC 8.11)
    m_connTest = new PushButton(NetworksPage::tr("Connection Test..."), this);
    m_connTest->setObjectName(QStringLiteral("btnConnectionTest"));
    m_connTest->setToolTip(NetworksPage::tr("Check the ports, the router, port forwarding and why a download is slow"));
    connect(m_connTest, &QPushButton::clicked, this, [this] { ConnectionTestDialog::open(core(), m_page); });

    m_identityBox = new QGroupBox(NetworksPage::tr("Network Identity"), this);
    m_identityBox->setObjectName(QStringLiteral("groupNetworkIdentity"));
    m_nameLabel = new StaticText(NetworksPage::tr("Screen Name:"), m_identityBox);
    m_name = new StaticText(core()->network()->screenName(), m_identityBox);
    m_name->setObjectName(QStringLiteral("screenName"));
    connect(core()->network(), &NetworkService::screenNameChanged, this, [this](const QString &n) {
        m_name->setText(n);
        relayout();   // [uig-617] the narrowest column keeps the name whole
    });
    m_change = new PushButton(NetworksPage::tr("Change"), m_identityBox);
    m_change->setObjectName(QStringLiteral("btnChangeName"));
    m_change->setToolTip(NetworksPage::tr("Choose another screen name: the name other users see in chat, the Hotlist and transfers"));
    connect(m_change, &QPushButton::clicked, this, &OverviewTab::changeScreenName);

    m_typeBox = new QGroupBox(NetworksPage::tr("Connection Type"), this);
    m_typeBox->setObjectName(QStringLiteral("groupConnectionType"));
    m_secondary = new QRadioButton(NetworksPage::tr("Make a secondary connection to the network"), m_typeBox);
    m_secondary->setObjectName(QStringLiteral("radioSecondary"));
    m_primary = new QRadioButton(NetworksPage::tr("Make a primary connection to the network"), m_typeBox);
    m_primary->setObjectName(QStringLiteral("radioPrimary"));
    // [ui-h] tips on every control
    // [set-1] what the choice really changes: the OctoMX Peer Network has no primary / secondary roles, every user
    // connects alike; passing connections on for others is "Act as a relay" (Settings)
    m_secondary->setToolTip(NetworksPage::tr("A shorter status line (only the time online) and no Host button for chat rooms. Searching, "
                                             "chat and downloads work the same."));
    m_primary->setToolTip(NetworksPage::tr("The status line counts your connections and searches per minute, and the Chat page offers Host "
                                           "for new rooms (the default)."));
    m_secondaryText = new WrapLabel(NetworksPage::tr(
        "On the OctoMX Peer Network every user connects the same way.  This choice only changes what OctoMX shows: "
        "the time online instead of the connection counts, and no Host button for chat rooms."), m_typeBox);
    m_primaryText = new WrapLabel(NetworksPage::tr(
        "The status line counts your connections and searches per minute, and you can host chat rooms.  Passing "
        "connections on for users who cannot accept incoming ones is set in Settings > Peer Network Options "
        "(\"Act as a relay for other users\"); limits for your line are on the Bandwidth Throttle page."), m_typeBox);
    (core()->settings()->b(keys::identity::PrimaryConnection) ? m_primary : m_secondary)->setChecked(true);
    connect(m_primary, &QRadioButton::toggled, this, [this](bool on) { core()->settings()->setValue(keys::identity::PrimaryConnection, on); });
    connect(core()->settings(), &Settings::changed, this, [this](const QString &key, const QVariant &v) {
        if (key == keys::identity::PrimaryConnection)
            (v.toBool() ? m_primary : m_secondary)->setChecked(true);
    });

    m_list = new MxListView(this);
    m_list->setObjectName(QStringLiteral("networkList"));
    m_list->setSortingEnabled(false);
    m_list->setRowHeight(16);
    m_list->setItemDelegate(new SwitchDelegate(m_list));
    m_model = new NetworkListModel(core()->network(), this);
    m_list->setModel(m_model);
    m_list->setDefaultColumnWidths({130, 380, 200});
    m_list->setFillColumns({NetworkListModel::State});
    // [uig-617] the names stay whole in a narrow list (the other columns give way), and the list is never narrower than
    // that beside the column (relayout()): again when the rows, the shown columns or the list's font change
    const auto keepNames = [this] {
        QStringList names;
        for (int r = 0; r < m_model->rowCount(); ++r)
            names << m_model->index(r, NetworkListModel::Network).data().toString();
        m_list->setMinimumColumnTexts(NetworkListModel::Network, names, kBoxLead);
        relayout();
    };
    keepNames();
    connect(m_model, &QAbstractItemModel::modelReset, this, keepNames);
    connect(m_model, &QAbstractItemModel::rowsInserted, this, keepNames);
    connect(m_list->header(), &QHeaderView::sectionResized, this, [this](int, int oldSize, int newSize) {
        if ((oldSize == 0) != (newSize == 0))   // a column shown or hidden: once QHeaderView has marked it so
            QMetaObject::invokeMethod(this, &OverviewTab::relayout, Qt::QueuedConnection);
    });
    m_list->installEventFilter(this);
    m_list->setStateKey(core()->settings(), QStringLiteral("networks"));
    connect(m_list, &MxListView::contextMenuAt, this, &OverviewTab::showMenu);
    // [6.13] a double click (or Enter) on a network connects it, as on the Other Protocol Networks tab; its tab opens
    // from the menu and from the strip
    connect(m_list, &MxListView::rowActivated, this, [this](const QModelIndex &vi) {
        core()->network()->connectNetwork(m_model->netAt(m_list->mapToSource(vi)));
    });
}

mx::Core *OverviewTab::core() const { return m_page->core(); }

void OverviewTab::refreshStatus(const QList<ReachNote> &notes)
{
    NetworkService *net = core()->network();
    const ConnState s = net->overallState();
    const QString textsBefore = m_headline->text() + QLatin1Char('\n') + m_detail->text();
    m_lamp->setState(s == ConnState::Connected ? 2 : s == ConnState::Connecting ? 1 : 0);
    m_headline->setText(coreText(net->overallHeadline()));   // [lang-1] the core's English texts
    m_connect->setEnabled(s != ConnState::Connected && s != ConnState::Connecting);
    m_disconnect->setEnabled(s == ConnState::Connected || s == ConnState::Connecting);
    m_model->setReachNotes(notes);
    m_detail->setToolTip(QString());
    if (s != ConnState::Connected || notes.isEmpty()) {
        m_detail->setText(coreTextLines(net->overallDetail()));
    } else {
        // [fw-ui] "Ready": searching and downloading work; that others can hardly reach you is said too, the networks
        // in the tool tip (the same words as the Connection Test's summary)
        QStringList what;
        for (const ReachNote &n : notes) what << coreText(n.clause);
        //: Networks page, OctoMX Peer Network, Connection Status, under "Ready" (one line, about 60 characters): connected, but a port is closed on some network
        m_detail->setText(NetworksPage::tr("You can search and download now; others can hardly reach you."));
        //: the tool tip of that line. %1: what others can still get on each network whose port is closed ("eD2k only through the server, not to LowID users, Kad not at all (no buddy yet)")
        m_detail->setToolTip(NetworksPage::tr("Others can hardly get your shared files: %1.\nSearching and downloading work. Forward the ports in your "
                                "router, or let OctoMX map them (Settings, Internet Connection, Incoming TCP Connections); the "
                                "Connection Test names the ports.").arg(what.join(QStringLiteral(", "))));
    }
    if (m_headline->text() + QLatin1Char('\n') + m_detail->text() != textsBefore)
        relayout();   // [uig-617] the narrowest column keeps them whole
}

void OverviewTab::setI2pText(const QString &text)
{
    if (text == m_i2p->text())
        return;
    m_i2p->setText(text);
    relayout();   // [uig-617] the narrowest column keeps it whole beside Connection Test
}

void OverviewTab::saveState() { m_list->saveState(); }

void OverviewTab::resizeEvent(QResizeEvent *) { relayout(); }

bool OverviewTab::eventFilter(QObject *watched, QEvent *e)
{
    // after the list has measured its texts in the new font
    if (watched == m_list && e->type() == QEvent::FontChange)
        QMetaObject::invokeMethod(this, &OverviewTab::relayout, Qt::QueuedConnection);
    return QWidget::eventFilter(watched, e);
}

void OverviewTab::relayout()
{
    // the column of the OctoMX Peer Network tab of 6.13 at the left, every number measured on reference/ref1_wikipedia_1024x709.jpg
    // (column x / y); the explanations of Connection Type take the lines they need, so the column fits the smallest
    // window (647 x 542). [uig-617] The list of networks takes the rest beside it, and is shown only where it gets what it
    // needs to show the names whole (minimumListWidth(): the names, the least of the other columns, a scroll bar; about
    // 160 px at 100 %). For it the column narrows by `d`, down to kColMinW, its buttons and boxes anchored at the right,
    // nothing cut (the screen name ends 20 px before Change, which is 145 px from the boxes' right edge). A narrower page (a small window, the Hotlist open, wide fonts) hides the list and keeps the classic
    // column of 6.16 whole (d = 0): the column is never cut and never moved for the list.
    const int x = S(8);
    const int listMin = m_list->minimumListWidth();
    const int lxClassic = x + S(kColW + 1 + 1) + S(8);   // the list's left edge beside the classic column
    // the narrowest column: kColMinW, or what the screen name, a radio's text or a text of Connection Status needs now
    // (a wide font, a translation, a longer state); a text longer than the classic column leaves the classic column
    int colMin = S(kColMinW);
    colMin = qMax(colMin, S(112 + 20 + 145) + m_name->fontMetrics().horizontalAdvance(m_name->text()));
    colMin = qMax(colMin, qMax(m_secondary->sizeHint().width(), m_primary->sizeHint().width()) + S(37));
    const auto widest = [](const QWidget *w, const QString &text) {
        int px = 0;
        for (const QString &line : text.split(QLatin1Char('\n')))
            px = qMax(px, w->fontMetrics().horizontalAdvance(line));
        return px;
    };
    // the headline and the detail are 380 px wide in the classic column, the I2P line 268 px (Connection Test beside it)
    colMin = qMax(colMin, S(kColW + 1) - S(380) + qMax(widest(m_headline, m_headline->text()), widest(m_detail, m_detail->text())));
    colMin = qMax(colMin, S(kColW + 1) - S(268) + widest(m_i2p, m_i2p->text()));
    const int dMax = qMax(0, S(kColW + 1) - colMin);
    const bool showList = width() - (lxClassic - dMax) >= listMin;
    const int d = showList ? qBound(0, lxClassic - (width() - listMin), dMax) : 0;
    m_list->setVisible(showList);
    if (showList)
        m_list->setGeometry(lxClassic - d, S(9), width() - (lxClassic - d), qMax(0, height() - S(9)));

    const int dl = d / 2;   // Connect gives half of it, Disconnect the rest: both keep their right edges' distance
    m_connect->setGeometry(SR(0, 9, 232, 22).translated(x, 0).adjusted(0, 0, -dl, 0));
    m_disconnect->setGeometry(SR(246, 9, 232, 22).translated(x - dl, 0).adjusted(0, 0, -(d - dl), 0));

    const int bw = kColW + 1;
    m_statusBox->setGeometry(SR(1, 42, bw, 89).translated(x, 0).adjusted(0, 0, -d, 0));
    m_lamp->move(SP(18, 21));
    m_headline->setGeometry(SR(66, 25, 380, 16).adjusted(0, 0, -d, 0));
    m_detail->setGeometry(SR(66, 46, 380, 14).adjusted(0, 0, -d, 0));
    m_i2p->setGeometry(SR(66, 64, 268, 14).adjusted(0, 0, -d, 0));
    m_connTest->setGeometry(SR(1 + 340, 42 + 62, 126, 21).translated(x - d, 0));
    m_connTest->raise();

    m_identityBox->setGeometry(SR(1, 142, bw, 61).translated(x, 0).adjusted(0, 0, -d, 0));
    m_nameLabel->setGeometry(SR(39, 25, 72, 14));
    m_name->setGeometry(SR(112, 25, 200, 14).adjusted(0, 0, -d, 0));
    if (fit::autoFit()) {   // [lang-2a] a translation: a longer label grows to the left, the name stays put
        const int lw = m_nameLabel->fontMetrics().horizontalAdvance(m_nameLabel->text()) + S(4);
        if (lw > S(72))
            m_nameLabel->setGeometry(qMax(S(8), S(111) - lw), S(25), lw, S(14));
    }
    m_change->setGeometry(SR(332, 23, 122, 22).translated(-d, 0));

    m_secondary->setGeometry(SR(15, 20, 440, 16).adjusted(0, 0, -d, 0));
    const int h1 = m_secondaryText->heightForWidth(S(418) - d);
    m_secondaryText->setGeometry(S(34), S(39), S(418) - d, h1);
    const int py = S(39) + h1 + S(9);
    m_primary->setGeometry(S(15), py, S(440) - d, S(16));
    const int h2 = m_primaryText->heightForWidth(S(428) - d);
    m_primaryText->setGeometry(S(34), py + S(21), S(428) - d, h2);
    m_typeBox->setGeometry(x + S(1), S(214), S(bw) - d, py + S(21) + h2 + S(7));
}

void OverviewTab::changeScreenName()
{
    ChangeNameDialog dlg(core()->network()->screenName(), m_page);
    if (dlg.exec() == QDialog::Accepted && !dlg.name().isEmpty())
        core()->network()->setScreenName(dlg.name());
}

QList<Net> OverviewTab::selectedNets() const
{
    QList<Net> l;
    for (const QModelIndex &i : m_list->selectedSourceRows())
        l << m_model->netAt(i);
    return l;
}

void OverviewTab::showMenu(const QModelIndex &viewIndex, const QPoint &globalPos)
{
    NetworkService *net = core()->network();
    // [iss-3] the rows every entry acts on: the selection when the clicked row is part of it
    QList<Net> nets;
    if (viewIndex.isValid())
        nets = m_list->selectionModel()->isSelected(viewIndex.sibling(viewIndex.row(), 0)) ? selectedNets()
                                                                                        : QList<Net>{m_model->netAt(m_list->mapToSource(viewIndex))};
    const int count = int(nets.size());
    QStringList keys;
    bool allEnabled = count > 0;
    for (Net n : std::as_const(nets)) {
        keys << netName(n);
        allEnabled = allEnabled && net->isEnabled(n);
    }
    const Net first = nets.value(0, Net::Unknown);
    auto *menu = new QMenu(this);
    menu->setObjectName(QStringLiteral("networkMenu"));
    menu->setAttribute(Qt::WA_DeleteOnClose);
    //: Networks page, Overview: the menu entry that shows the tab of the network
    QAction *open = menu->addAction(tr("Open Tab"), this, [this, first] { emit openNetwork(first); });
    open->setToolTip(tr("Show everything about this network: its state, its servers or users and its map"));
    open->setEnabled(m_page->hasTab(first));
    selmenu::oneRow(open, count);
    menu->addSeparator();
    QAction *c = menu->addAction(NetworksPage::tr("Connect"), this, [net, nets] { for (Net n : nets) net->connectNetwork(n); });
    QAction *d = menu->addAction(NetworksPage::tr("Disconnect"), this, [net, nets] { for (Net n : nets) net->disconnectNetwork(n); });
    // [iss-3] checked = every selected network is on; a click sets it for all of them
    QAction *en = menu->addAction(NetworksPage::tr("Enabled"));
    en->setCheckable(true);
    en->setChecked(allEnabled);
    connect(en, &QAction::triggered, this, [net, nets, allEnabled] { for (Net n : nets) net->setEnabled(n, !allEnabled); });
    for (QAction *a : {c, d, en}) {
        a->setEnabled(count > 0);
        selmenu::targets(a, keys);
    }
    menu->addSeparator();
    // [6.13] everything the servers of the network said
    QAction *msgs = menu->addAction(NetworksPage::tr("View Server Messages"), this, [this, first] { m_page->viewServerMessages(first, QString()); });
    msgs->setEnabled(count > 0 && networkActions(first).can(NetworkActions::Messages));
    selmenu::oneRow(msgs, count);
    //: Networks page, Overview: the menu entry that opens the settings of the network
    QAction *st = menu->addAction(tr("Settings..."), this, [this, first] {
        for (const NetworkTabInfo &t : networkTabs())
            if (t.net == first) m_page->mainWindow()->openSettings(QString::fromLatin1(t.settingsPage));
    });
    st->setToolTip(tr("Open the settings of this network"));
    st->setEnabled(count > 0);
    selmenu::oneRow(st, count);
    menu->addSeparator();
    selmenu::notRows(menu->addAction(NetworksPage::tr("Select All"), m_list, &QTreeView::selectAll));
    tips::explainMenu(menu);   // [ui-g] tool tips + status bar text of the entries
    menu->popup(globalPos);
}

} // namespace mx::ui
