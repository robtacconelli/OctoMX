// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] A list of the runs of a map (lookups, searches: MapRun), keyed by MapRun::id. Kad's lookups and BitTorrent's
// DHT lookups use it (review M8, G10).
//
// setRuns() merges, it never resets: a run that went is removed, a new one is inserted at its place, one that moved is
// moved, one that changed gets dataChanged. So a row stays the same row (selection, scroll position) while its run is
// there, whatever order the network gives. Precondition: the ids of one call are unique (MapRun::id is, mx/network_map.h).
// It is asserted; in a build without asserts a repeated id is left out, so the list never holds one run twice.
//
// The columns are written like the tab's (map_columns.h): a title, the text of a run, numbers to the right.
#pragma once

#include <QtCore/QAbstractTableModel>

#include <functional>

#include "mx/network_map.h"

namespace mx::ui {

struct RunColumn {
    QString title;
    std::function<QString(const MapRun &)> text;
    bool right = false;          // a number
};

class RunListModel : public QAbstractTableModel {
public:
    explicit RunListModel(QList<RunColumn> columns, QObject *parent = nullptr);
    // the colour of a whole row (empty function or colour: the list's)
    void setRowColor(std::function<QColor(const MapRun &)> color) { m_color = std::move(color); }

    void setRuns(const QList<MapRun> &runs);
    const QList<MapRun> &runs() const { return m_runs; }
    QString idAt(const QModelIndex &i) const { return i.isValid() ? m_runs.value(i.row()).id : QString(); }
    int rowOf(const QString &id) const;      // -1 = none

    int rowCount(const QModelIndex &p = {}) const override { return p.isValid() ? 0 : int(m_runs.size()); }
    int columnCount(const QModelIndex &p = {}) const override { return p.isValid() ? 0 : int(m_columns.size()); }
    QVariant data(const QModelIndex &i, int role) const override;
    QVariant headerData(int section, Qt::Orientation o, int role) const override;

private:
    QList<RunColumn> m_columns;
    std::function<QColor(const MapRun &)> m_color;
    QList<MapRun> m_runs;
};

} // namespace mx::ui
