// SPDX-License-Identifier: GPL-3.0-or-later
// The tab "Protocol Networks" of the Networks page (UI_SPEC 8.2, docs/designs/network-maps/tabs.md): every network and its
// servers, bootstrap nodes, peers or indexes in one tree, with the nine buttons, the menu and the keys of the tab "Other
// Protocol Networks" of 6.16, whose look and behaviour it keeps. A snapshot of all networks at once; the view of one
// network, with its map, is on Network Maps.
//
// It is built on what the network views use: the rows come from the page's ServerSource (NetworkTreeModel), and every
// action is the one of a network's view (ServerActions; Find, Import and Export .MET and the server messages of the
// page). What a network cannot do is greyed here, by the same table (network_actions.h, rowCan).
#pragma once

#include <QtWidgets/QWidget>

#include "mx/diagnostics.h"
#include "ui/models/server_model.h"

namespace mx {
class Core;
}

namespace mx::ui {

class MxListView;
class NetworksPage;
class NetworkTreeModel;
class PushButton;
class ServerActions;

class ProtocolTab : public QWidget {
    Q_OBJECT
public:
    // the buttons from the left, as in 6.16
    enum Button { Connect, Disconnect, StopAttempts, Add, Edit, Remove, FindMet, ImportMet, ExportMet, ButtonCount };

    explicit ProtocolTab(NetworksPage *page, QWidget *parent = nullptr);
    MxListView *list() const { return m_list; }
    NetworkTreeModel *model() const { return m_model; }
    PushButton *button(Button b) const { return m_buttons.at(b); }
    // the tab is on the screen (or no longer): only then its rows are read
    void setShown(bool on);
    void setReachNotes(const QList<mx::ReachNote> &notes);
    void saveState();

public slots:
    void showMenu(const QModelIndex &viewIndex, const QPoint &globalPos);

protected:
    void resizeEvent(QResizeEvent *) override;

private:
    mx::Core *core() const;
    const ServerActions &actions() const;
    // the selected rows; a network row has hasServer false and its network in `nets`
    struct Selection {
        QList<NetRow> servers;
        QList<mx::Net> nets;
        mx::Net first = mx::Net::Unknown;           // the network of the first selected row
        bool isEmpty() const { return servers.isEmpty() && nets.isEmpty(); }
        int count() const { return int(servers.size() + nets.size()); }
    };
    Selection selection(const QModelIndexList &rows) const;
    Selection selected() const;
    void act(Button b);
    void connectSelection(const Selection &s, bool on);
    void add(const Selection &s);
    void enableButtons();

    NetworksPage *m_page;
    QList<PushButton *> m_buttons;
    PushButton *m_connTest;
    MxListView *m_list;
    NetworkTreeModel *m_model;
};

} // namespace mx::ui
