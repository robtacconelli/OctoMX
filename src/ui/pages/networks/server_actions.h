// SPDX-License-Identifier: GPL-3.0-or-later
// What the user can do with the rows of a network's servers, bootstrap nodes, peers and indexes: Connect, Disconnect,
// Add, Edit, Remove, with their windows and questions. The one implementation for the list of a network's view (Network
// Maps) and the tree of Protocol Networks (docs/designs/network-maps/tabs.md). What a network can do at all is the table
// of network_actions.h; what works on a row, rowCan().
//
// A row's network is its server's `net` (ServerSource sets it), so one call can act on the rows of several networks (the
// tree). Every text that names a row follows the rules of the page: an outside name by the rule of mapText, an address
// hidden while Hide Addresses is on, and no window that would show an address while it is on.
#pragma once

#include <QtCore/QCoreApplication>

#include "ui/models/server_model.h"
#include "ui/pages/networks/network_actions.h"

class QWidget;

namespace mx::ui {

class NetworksPage;

class ServerActions {
    // the texts keep the context of the network's tab, where they were written and translated first
    Q_DECLARE_TR_FUNCTIONS(mx::ui::NetworkTab)
public:
    explicit ServerActions(NetworksPage *page) : m_page(page) {}

    // a row of one server, as the lists have it
    static NetRow serverRow(const mx::ServerEntry &e);
    // whether the action works on one row of these at least (rowCan)
    static bool any(NetworkActions::Action a, const QList<NetRow> &rows);

    // Connect (on) or Disconnect of the rows that can; the others are left as they are
    void connectRows(const QList<NetRow> &rows, bool on) const;
    // the window of Add for this network: one link for ed3k, else network, name, host and port, the network changeable
    void add(QWidget *parent, mx::Net n) const;
    // the window of Edit for one row; nothing while Hide Addresses is on (the window shows the address)
    void edit(QWidget *parent, const NetRow &row) const;
    // the question, then Remove of the rows that can go; Web: a window when none can, or when the network kept one.
    // [6.17] rows of several networks: one question per network, in the tree's order; Cancel stops the rest
    void remove(QWidget *parent, const QList<NetRow> &rows) const;

    // the question before Remove of these rows (of one network). All of Web: the index's file is deleted for good, and it names the indexes
    // that go (up to 10) and says how many selected ones stay (`leftOut`)
    static QString removeQuestion(const QList<NetRow> &victims, int leftOut = 0);
    static QString builtInIndexWords();            // Web: why Remove is greyed
    static QString hiddenWindowWords();            // [rev2] why Edit and Copy Address are greyed under Hide Addresses
    // [maps-618] Web: why Remove cannot take this index (ServerEntry::removeReason), as whole sentences; empty: it can.
    // THE one text of the button's tip, status tip and accessible description, the menu entry's tip and the window
    // after a refused or failed Remove
    static QString removeReasonWords(const mx::ServerEntry &e);
    // the same for a selection: the reason of its first row that cannot go, after its name when more are selected
    static QString removeWhyWords(const QList<NetRow> &rows);

private:
    bool hasNodeOfLink(const QString &link) const;
    void tellRefusedRemoves(QWidget *parent, const QList<NetRow> &victims) const;   // Web: the rows the plugin kept

    NetworksPage *m_page;
};

} // namespace mx::ui
