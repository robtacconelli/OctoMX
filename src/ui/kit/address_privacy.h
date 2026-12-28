// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] "Hide Addresses" of the Networks page (ui/networkMapHideAddresses): no address and no ID of a server, node or
// user is shown on the page, for a picture the user wants to show others. One switch for the whole interface, kept in
// the settings: AddressPrivacy follows the key (attached once, like Fonts), and whoever writes the key (the menu entry
// of a network's tab, the Advanced page) is followed at once; changed() tells the windows that show addresses.
// The helpers below are what the page, its lists and the map views call; they read the switch, never keep a copy.
#pragma once

#include <QtCore/QMetaObject>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QStringList>

#include "mx/typed_text.h"
#include "mx/types.h"

namespace mx {
class Settings;
}

namespace mx::ui {

class AddressPrivacy : public QObject {
    Q_OBJECT
public:
    static AddressPrivacy *instance();
    void attach(mx::Settings *s);   // nullptr: addresses are shown
    bool hidden() const { return m_hidden; }

signals:
    void changed(bool hidden);

private:
    using QObject::QObject;
    QPointer<mx::Settings> m_settings;
    QMetaObject::Connection m_conn;
    bool m_hidden = false;
};

bool hideAddresses();                             // AddressPrivacy::instance()->hidden()
QString shownAddress(const QString &address);     // the address, or "hidden"
// [6.17] what Hide Addresses hides of these addresses, longest first: each address, its host without the port and, for an
// address with a scheme (a tracker's udp://host:port/announce, an index's https://host/...), its host with and without
// the port. Taken once for many texts (ServerSource::forms keeps them per network)
QStringList addressForms(const QStringList &addresses);
// a text that can name a server by its address, with each of these forms as "hidden" while Hide Addresses is on
QString withoutAddressForms(const QString &text, const QStringList &forms);
QString withoutAddresses(const QString &text, const QStringList &addresses);   // withoutAddressForms(addressForms())
// The three kinds of text someone else wrote, while Hide Addresses is on (without it each as it is). [6.17] A field says
// which kind it is by its type, never by guessing from the text:
//   - a free text (a server's message, its description): every address in it as "hidden": a URL, an IPv4 address (with
//     its port or not), an IPv6 address bare, in brackets (with its port) or IPv4-mapped, a host name with its port or
//     without. What is no address stays: a version (0.50.1, 1.2), a time (12:30:05), a ratio (4:3), a quad that starts
//     with 0. A file name such as "readme.txt" reads as a host and is hidden too (better one word too many under Hide)
QString withoutAddressesInText(const QString &text);
//   - a name (of a server, user, node or index, chosen by its owner): its own addresses (withoutAddresses), then
//     everything withoutAddressesInText hides. A dotted quad in a name is an address ("Welcome 203.0.113.7"), and so
//     is a word with dots that ends in letters ("Mr.Smith" reads as a host). Every list of the Networks page and its
//     tree show a row's name through the rule of its network (ServerModel::rowName), which calls this
QString withoutAddressesInName(const QString &name, const QStringList &own);
//   - a program (a Gnutella vendor, an ed3k hello agent, the program an OctoMX or rats peer names): the same as a name,
//     but a dotted quad without a port is its version and stays ("Shareaza 2.7.10.2"); with a port it is hidden
QString withoutAddressesInProgram(const QString &program, const QStringList &own);
// [rev2] a text of a window the Networks page opens (the Connection Test, the program's own words) while Hide Addresses
// is on: without the forms of the addresses of every row of every network (ServerSource::pageForms), then without the
// addresses that remain (as withoutAddressesInText, but a host name without a port and a link stay: the program's own
// words name its files, "octomx.log", and its help pages)
QString withoutPageAddresses(const QStringList &pageForms, const QString &text);
// [maps-3] a text of the lower layers with each value of someone else in it (a user place, an e place, a whole text of
// someone else) as "hidden": the words of the program stay and are translated by coreText() after this. Without Hide
// Addresses the text as it is
mx::TypedText withoutOthersValues(const mx::TypedText &text);

} // namespace mx::ui
