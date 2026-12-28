// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] The columns of a network's list (ServerModel RowColumn), written the same way in every view:
//
//     ColumnList l(plainColor);                                  // the colour of every column that sets none
//     l.add(tr("ID"), 90, idText);
//     l.add(tr("Bits"), 44, bitsText).right().sortBy(bitsSort);
//     l.add(tr("Last answer"), 130, lastText).sortBy(lastSort).fill();
//     return l.list();
//
// A Column is a handle on the column just added: use it in the same statement (the next add() may move the list).
// A text, sort or colour function that reads the view's clock or map captures `this`: the view lives as long as its
// tab and is deleted with it, before the list is (NetworkTab creates the view first), so no list paints without it.
#pragma once

#include <QtCore/QList>

#include "ui/models/server_model.h"

namespace mx::ui {

class ColumnList {
public:
    using Text = std::function<QString(const NetRow &)>;
    using Sort = std::function<QVariant(const NetRow &)>;
    using Color = std::function<QColor(const NetRow &)>;

    class Column {
    public:
        Column &right() { m_c->right = true; return *this; }        // a number: aligned to the right
        Column &fill() { m_c->fill = true; return *this; }          // takes the room that is left
        Column &sortBy(Sort s) { m_c->sort = std::move(s); return *this; }
        Column &colorBy(Color c) { m_c->color = std::move(c); return *this; }   // instead of the list's colour

    private:
        friend class ColumnList;
        explicit Column(RowColumn *c) : m_c(c) {}
        RowColumn *m_c;
    };

    // `color`: of every column that sets none (empty: the row's own, ServerModel's state colours)
    explicit ColumnList(Color color = {}) : m_color(std::move(color)) {}
    Column add(const QString &title, int width, Text text);
    const QList<RowColumn> &list() const { return m_list; }

private:
    Color m_color;
    QList<RowColumn> m_list;
};

// the columns most networks start from
namespace columns {
RowColumn name(int width = 160);
RowColumn address(int width = 150);
RowColumn state(int width = 260);        // ServerModel::serverStatusText of a server; empty for a node
}

} // namespace mx::ui
