// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/maps/map_columns.h"

#include <QtCore/QObject>

#include "ui/pages/maps/map_words.h"

namespace mx::ui {

ColumnList::Column ColumnList::add(const QString &title, int width, Text text)
{
    RowColumn c;
    c.title = title;
    c.width = width;
    c.text = std::move(text);
    c.color = m_color;
    m_list << c;
    return Column(&m_list.last());
}

namespace columns {
RowColumn name(int width)
{
    RowColumn c;
    //: Networks page, a column of a network's list: the name of the row
    c.title = MapWords::tr("Name");
    c.width = width;
    c.text = &ServerModel::rowName;
    return c;
}

RowColumn address(int width)
{
    RowColumn c;
    //: Networks page, a column of a network's list: the address of the row
    c.title = MapWords::tr("Address");
    c.width = width;
    c.text = &ServerModel::rowAddress;
    return c;
}

RowColumn state(int width)
{
    RowColumn c;
    //: Networks page, a column of a network's list: what the row does now
    c.title = MapWords::tr("State");
    c.width = width;
    c.fill = true;
    c.text = [](const NetRow &r) { return r.hasServer ? ServerModel::serverStatusText(r.server) : QString(); };
    return c;
}
} // namespace columns

} // namespace mx::ui
