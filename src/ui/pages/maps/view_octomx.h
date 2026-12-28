// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] What the tab "OctoMX" of the Networks page asks of the rest of the window (view_octomx.cpp): a user's Browse,
// Whois or message window, and a chat room. The view only asks; the main window (or the page) does it, so the views stay
// below the window and know no page. The Networks page connects them when it builds the tab
// (NetworksPage::connectRequests()): Browse, Whois and Send Message to the main window's openBrowse(), openWhois() and
// openPrivateMessage(), a room to ChatPage::join() (and the Chat page in front when the room is already open there).
#pragma once

#include <QtCore/QObject>

#include "mx/types.h"

namespace mx::ui {

class NetworkView;

class OctomxRequests : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

signals:
    void browse(const mx::UserRef &user);
    void message(const mx::UserRef &user);
    void whois(const mx::UserRef &user);
    // a double click on a room: the Chat page joins it, or fronts it when it is open there (joined: show the Chat page).
    // [maps-618] roomId: the room's id exactly (om::roomIdOf()); shownName: its name as the map shows it, for the words
    void enterRoom(const QString &roomId, const QString &shownName, bool joined);
};

// the requests of the OctoMX view; null for any other view
OctomxRequests *octomxRequests(NetworkView *view);

} // namespace mx::ui
