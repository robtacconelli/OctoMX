// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] The words of the network maps: ONE translation context, "NetworkMaps", for every view.
//
// * In a view class: put Q_DECLARE_TR_FUNCTIONS(NetworkMaps) in the class (not Q_OBJECT) and write tr("...").
//   Write the macro itself, not a macro of our own around it: lupdate reads the source and knows only Qt's.
// * Outside a class (a helper in the anonymous namespace): MapWords::tr("...").
// * A number that counts something takes %n: tr("%n contact(s)", nullptr, n). A large count in the page's own form
//   (fmt::number, "12,400") is %1 with the count as the plural's n: tr("%1 user(s)", nullptr, words::plural(n)). Two
//   counted nouns: two texts, each with its own plural, joined by comma().
// * A sentence is one text with places (%1, %2), filled by one arg(a, b) call; never "text" + ", " + tr("text"), never
//   .arg(a).arg(b) (tools/check-arg-chains.py).
// * A word two views share is a function below, written once (and translated once).
#pragma once

#include <climits>

#include <QtCore/QCoreApplication>
#include <QtCore/QString>

namespace mx::ui {

struct MapWords {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
};

namespace words {
QString you();                               // the dot of this computer: "You"
QString ms(qint64 ms);                       // "48 ms"
QString seconds(const QString &number);      // "2 s", "1.5 s" (number already in the locale's form)
QString searchHint();                        // a picture of a search before the first one
QString firstNumbers();
QString hourAgo();                           // [maps-3] the left end of a chart of the last hour: "60 min ago"
QString chartNow();                          // [maps-3] the right end of a chart: "now"                      // [maps-3] a chart of counters before its first numbers
QString noNodeYet();                         // [maps-3] a picture of nodes while the network runs and knows none
QString waiting();                           // asked, no answer yet (a legend)
QString noAnswer();                          // asked, no answer (a legend)
QString youCalled();                         // who opened a link: we
QString theyCalled();                        // who opened a link: the other side
QString relayed();                           // a link through another user
QString throughAnotherUser();                // the address of a relayed peer
QString copyId();                            // the menu entry (NetworkView::addCopyId)
// "%1 of %n shown": `shown` of `total` (the plural agrees with the total)
QString shownOf(qint64 shown, qint64 total);
// [maps-3] the three ways two parts of a text are joined (each translated once, for every view):
QString comma(const QString &a, const QString &b);   // "%1, %2": two parts of one line ("Connected for 2 h, takes no searches")
QString colon(const QString &a, const QString &b);   // "%1: %2": a thing and what is said of it ("eMule: 40 results")
QString paren(const QString &a, const QString &b);   // "%1 (%2)": a text and a remark on it ("Connections (40 of 2 000 shown)")
QString listOf(const QStringList &parts);            // the parts one after the other with comma(); empty: empty
// [maps-3] the number a plural is chosen by (tr(text, comment, n)): a count of 64 bits, or -1 for "not told", made an int
inline int plural(qint64 n) { return n <= 0 ? 0 : n >= INT_MAX ? INT_MAX : int(n); }
} // namespace words

} // namespace mx::ui
