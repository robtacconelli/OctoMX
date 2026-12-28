// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/maps/map_words.h"

#include <climits>

#include "ui/kit/format.h"

namespace mx::ui::words {

//: Networks page, a map: the dot of this computer
QString you() { return MapWords::tr("You"); }

//: Networks page, a map: a time in milliseconds
QString ms(qint64 ms) { return MapWords::tr("%1 ms").arg(fmt::number(ms)); }

//: Networks page, a map: a time in seconds. %1: a number, "2" or "1.5"
QString seconds(const QString &number) { return MapWords::tr("%1 s").arg(number); }

//: Networks page, a map of searches before the first search
QString searchHint() { return MapWords::tr("Search for something: the map shows who answers."); }

//: Networks page, in place of a chart of counters that has no numbers yet
QString firstNumbers() { return MapWords::tr("The first numbers come a few seconds after the start."); }
//: Networks page, a chart of the last hour: its left end
QString hourAgo() { return MapWords::tr("60 min ago"); }
//: Networks page, a chart: its right end, the present moment
QString chartNow() { return MapWords::tr("now", "the right end of a chart"); }
//: Networks page, in place of a picture of nodes: the network runs and knows no node yet
QString noNodeYet() { return MapWords::tr("No node is known yet."); }
//: Networks page, the legend of a map: a node that was asked and has not answered yet
QString waiting() { return MapWords::tr("waiting"); }

//: Networks page, the legend of a map: a node that was asked and did not answer
QString noAnswer() { return MapWords::tr("no answer"); }

//: Networks page, a map: who opened the link to this peer: we
QString youCalled() { return MapWords::tr("you called"); }

//: Networks page, a map: who opened the link to this peer: the peer
QString theyCalled() { return MapWords::tr("they called"); }

//: Networks page, a map: a link that goes through another user
QString relayed() { return MapWords::tr("relayed"); }

//: Networks page, a map: the address of a peer reached through another user
QString throughAnotherUser() { return MapWords::tr("through another user"); }

//: Networks page, the menu of a network's list: copies the IDs of the rows
QString copyId() { return MapWords::tr("Copy ID"); }

//: Networks page, a map: some of the nodes are drawn. %1: how many are drawn; %n: how many there are
QString shownOf(qint64 shown, qint64 total) { return MapWords::tr("%1 of %n shown", nullptr, int(qMin<qint64>(total, INT_MAX))).arg(fmt::number(shown)); }

//: Networks page, a map: two parts of one line, as "Connected for 2 h, takes no searches now". Keep the order if you can
QString comma(const QString &a, const QString &b) { return MapWords::tr("%1, %2").arg(a, b); }
//: Networks page, a map: a thing and what is said of it, as "eMule: 40 results". %1: the thing; %2: what is said
QString colon(const QString &a, const QString &b) { return MapWords::tr("%1: %2").arg(a, b); }
//: Networks page, a map: a text and a remark on it, as "Connections (40 of 2 000 shown)". %1: the text; %2: the remark
QString paren(const QString &a, const QString &b) { return MapWords::tr("%1 (%2)").arg(a, b); }
QString listOf(const QStringList &parts)
{
    QString s = parts.value(0);
    for (qsizetype i = 1; i < parts.size(); ++i) s = comma(s, parts.at(i));
    return s;
}
} // namespace mx::ui::words
