// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/maps/run_list_model.h"

#include <QtCore/QSet>

#include "ui/models/roles.h"

namespace mx::ui {

RunListModel::RunListModel(QList<RunColumn> columns, QObject *parent) : QAbstractTableModel(parent), m_columns(std::move(columns)) {}

int RunListModel::rowOf(const QString &id) const
{
    for (int i = 0; i < m_runs.size(); ++i)
        if (m_runs.at(i).id == id) return i;
    return -1;
}

void RunListModel::setRuns(const QList<MapRun> &given)
{
    // the precondition: one run per id (a repeated one is left out)
    QList<MapRun> runs;
    QSet<QString> ids;
    for (const MapRun &r : given) {
        Q_ASSERT_X(!ids.contains(r.id), "RunListModel::setRuns", "two runs with one id");
        if (ids.contains(r.id)) continue;
        ids.insert(r.id);
        runs << r;
    }
    // 1. the runs that went
    for (int i = int(m_runs.size()) - 1; i >= 0; --i) {
        if (ids.contains(m_runs.at(i).id)) continue;
        beginRemoveRows({}, i, i);
        m_runs.removeAt(i);
        endRemoveRows();
    }
    // 2. row by row: what is at row i now is runs[i] after this step (moved up, or new); at most kMapMaxRuns rows,
    // so the search for a moved one is short
    for (int i = 0; i < runs.size(); ++i) {
        const MapRun &want = runs.at(i);
        if (i < m_runs.size() && m_runs.at(i).id == want.id) {
            if (!(m_runs.at(i) == want)) {
                m_runs[i] = want;
                emit dataChanged(index(i, 0), index(i, columnCount() - 1));
            }
            continue;
        }
        int from = -1;
        for (int j = i + 1; j < m_runs.size() && from < 0; ++j)
            if (m_runs.at(j).id == want.id) from = j;
        if (from < 0) {
            beginInsertRows({}, i, i);
            m_runs.insert(i, want);
            endInsertRows();
            continue;
        }
        beginMoveRows({}, from, from, {}, i);
        m_runs.move(from, i);
        endMoveRows();
        if (!(m_runs.at(i) == want)) {
            m_runs[i] = want;
            emit dataChanged(index(i, 0), index(i, columnCount() - 1));
        }
    }
    Q_ASSERT(m_runs.size() == runs.size());
}

QVariant RunListModel::data(const QModelIndex &i, int role) const
{
    if (!i.isValid() || i.row() >= m_runs.size() || i.column() >= m_columns.size()) return {};
    const MapRun &r = m_runs.at(i.row());
    const RunColumn &c = m_columns.at(i.column());
    switch (role) {
    case Qt::DisplayRole: return c.text ? c.text(r) : QString();
    case Qt::ForegroundRole: {
        const QColor color = m_color ? m_color(r) : QColor();
        return color.isValid() ? QVariant(color) : QVariant();
    }
    case Qt::TextAlignmentRole: return int((c.right ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
    case IdRole: return r.id;
    default: return {};
    }
}

QVariant RunListModel::headerData(int section, Qt::Orientation o, int role) const
{
    if (o != Qt::Horizontal || section < 0 || section >= m_columns.size()) return {};
    if (role == Qt::TextAlignmentRole) return int((m_columns.at(section).right ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
    if (role == Qt::DisplayRole) return m_columns.at(section).title;
    return {};
}

} // namespace mx::ui
