// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The first tab of the Networks page (docs/designs/network-maps/tabs.md): what belongs to no single network
// and the list of networks. The classic column of the OctoMX Peer Network tab of 6.13 (UI_SPEC 3.1.1, measured on ref1):
// Connect / Disconnect, the group boxes Connection Status (lamp, headline, detail, I2P, Connection Test), Network
// Identity (screen name, Change) and Connection Type (secondary, then primary, each with its explanation); beside it the
// black list of networks, each with the box that switches it on or off (a check state of NetworkListModel).
#pragma once

#include <QtWidgets/QWidget>

#include "mx/diagnostics.h"
#include "mx/types.h"

class QGroupBox;
class QLabel;
class QRadioButton;

namespace mx {
class Core;
}

namespace mx::ui {

class MxListView;
class NetworkListModel;
class NetworksPage;
class PushButton;
class StaticText;
class StatusIndicator;
class WrapLabel;

class OverviewTab : public QWidget {
    Q_OBJECT
public:
    explicit OverviewTab(NetworksPage *page, QWidget *parent = nullptr);
    MxListView *list() const { return m_list; }
    NetworkListModel *model() const { return m_model; }
    // lamp, headline, detail, buttons and the list; [fw-ui] notes: the networks others cannot reach
    void refreshStatus(const QList<mx::ReachNote> &notes);
    void setI2pText(const QString &text);
    void saveState();
    void showMenu(const QModelIndex &viewIndex, const QPoint &globalPos);

signals:
    void openNetwork(mx::Net n);

protected:
    void resizeEvent(QResizeEvent *) override;
    bool eventFilter(QObject *watched, QEvent *e) override;

private:
    void relayout();
    mx::Core *core() const;
    void changeScreenName();
    QList<mx::Net> selectedNets() const;
    NetworksPage *m_page;
    QGroupBox *m_statusBox, *m_identityBox, *m_typeBox;
    StatusIndicator *m_lamp;
    QLabel *m_headline;
    StaticText *m_detail, *m_i2p, *m_nameLabel, *m_name;
    PushButton *m_connect, *m_disconnect, *m_connTest, *m_change;
    QRadioButton *m_secondary, *m_primary;
    WrapLabel *m_secondaryText, *m_primaryText;
    MxListView *m_list;
    NetworkListModel *m_model;
};

} // namespace mx::ui
