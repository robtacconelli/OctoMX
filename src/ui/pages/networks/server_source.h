// SPDX-License-Identifier: GPL-3.0-or-later
// The servers, bootstrap nodes, peers and indexes of each network, as the interface shows them: the one reader of
// NetworkService::servers() (docs/designs/network-maps/tabs.md, "Protocol Networks"). One for each NetworkService
// (ServerSource::of): the list of a network's view (Network Maps), the tree of Protocol Networks, the window Server
// Messages, the Connection Test and Overview's words take their rows and the addresses Hide Addresses hides from here,
// so a row says the same everywhere.
//
// A change the core reports (serversChanged) marks the network's list as old at once and passes the news on once per
// turn of the event loop, however often the core said it (a reader asks again only then). The list is read when a
// reader asks for it, which only a list on the screen does. Reading asks the core nothing new: servers() returns what
// the core has. Every entry of servers() is in the form the screen may show (ServerModel::shownServer), and its `net`
// is the network it was asked for; raw() is the core's own (Export .MET writes the user's data as it is).
#pragma once

#include <QtCore/QHash>
#include <QtCore/QObject>
#include <QtCore/QSet>
#include <QtCore/QStringList>

#include "mx/types.h"

namespace mx {
class NetworkService;
}

namespace mx::ui {

class ServerSource : public QObject {
    Q_OBJECT
public:
    // the one of this NetworkService (made at the first call, a child of it)
    static ServerSource *of(mx::NetworkService *net);
    explicit ServerSource(mx::NetworkService *net, QObject *parent = nullptr);   // tests: one of their own
    // the network's list (a shared copy); read from the core the first time it is asked for after a change. Unknown
    // (I2P): none
    QList<mx::ServerEntry> servers(mx::Net n);
    // the same as the core holds it (names and texts as they are; `net` set)
    QList<mx::ServerEntry> raw(mx::Net n);
    // the same, read at once: after an action whose answer is in the core's list before it says so (Remove on Web, Add
    // of an ed3k node)
    QList<mx::ServerEntry> readNow(mx::Net n);
    // what Hide Addresses hides of the addresses of the network's rows (addressForms), kept until its list changes
    QStringList forms(mx::Net n);
    QStringList pageForms();   // the same of every network
    // a text of the program that may name the network's rows by their addresses and hold their names (its state words:
    // "Connected to <server's name>"), without the forms of those addresses and then without any address or host
    // (withoutAddressesInText) while Hide Addresses is on (nothing is read without it)
    QString withoutNetworkAddresses(mx::Net n, const QString &text);
    int reads() const { return m_reads; }   // tests: how often the core was asked

signals:
    void changed(mx::Net n);                // Unknown: every network

private:
    struct List {
        QList<mx::ServerEntry> raw, shown;
        QStringList forms;
        bool old = true;
    };
    void markOld(mx::Net n);
    void tellChanged();
    List &fresh(mx::Net n);

    mx::NetworkService *m_net;
    QHash<mx::Net, List> m_lists;
    QSet<mx::Net> m_pending;   // changes not told yet (Unknown: all)
    int m_reads = 0;
};

} // namespace mx::ui
