// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: the Transfers models (UI_SPEC §3.6, §2.3, §8.7).
// One instance shows the downloads (file rows with their sources as children), another the
// uploads (flat). Rows are updated in place from mx::TransferService signals; source children
// are inserted / removed by count, so selection and expansion survive updates.
// [ui-k] The model sorts its file rows itself (no proxy: rows and indexes of the view are those of the
// model). Every row has a uid that never changes and grows with the arrival of the row: it is the
// internal id of the row's children (they stay valid when their parent moves) and the order
// of a list nobody sorted. The sources of a download keep the order the core gives them.
#pragma once

#include <functional>

#include <QtCore/QAbstractItemModel>
#include <QtCore/QHash>
#include <QtGui/QColor>

#include "mx/types.h"
#include "ui/models/roles.h"

class QTimer;

namespace mx {
class TransferService;
class Settings;
}

namespace mx::ui {

namespace transfers {
enum DownloadColumn { DFile = 0, DUser, DSpeed, DBytes, DStatus, DRate, DTimeLeft,
                      DFileDown, DFileUp, DSession, DTotal, DRatio, DColumnCount };
enum UploadColumn { UFile = 0, UUser, USpeed, UBytes, UStatus, URate, UTimeLeft, UColumnCount = DColumnCount };
// [ui-l] the last five, the same in both lists and hidden until the user shows them: what moves for the
// file now and what was uploaded of it, over all networks (TransferService::fileTraffic). [iss-1] In the
// uploads list, where every row is one upload to one user, Up Speed is the speed of that upload.
QList<int> trafficColumns();
// colour of a status string / state (UI_SPEC §2.3)
QColor statusColor(const QString &statusText, mx::TransferState st, bool upload);
QColor sourceStatusColor(const mx::TransferSource &s);
QString classicSourceStatus(const QString &raw);   // [qa-1] bare engine peer states -> original WinMX wording
QString displayStatus(const mx::TransferInfo &t);
QString networksText(const QList<mx::Net> &nets);           // [ui-e] "BT+eD2k"
QString sourceNetworkText(const mx::TransferSource &s);     // [ui-e] "eD2k", "OctoMX, DSL", "BT DHT"
bool isFinished(const mx::TransferInfo &t);
bool showsBar(const mx::TransferInfo &t);   // [ui-i] the Status cell of a download row is a bar (map)
// [ui-k] what a file row is sorted by in a column: text, or a number with a second one for ties. A row
// that shows nothing in the column (no rate, no time left) has no value: it is last in both directions.
struct SortValue {
    bool known = false;
    QString text;
    qint64 a = 0, b = 0;
};
} // namespace transfers

class TransferModel : public QAbstractItemModel {
    Q_OBJECT
public:
    TransferModel(mx::TransferService *svc, bool uploads, mx::Settings *settings = nullptr, QObject *parent = nullptr);

    QModelIndex index(int row, int column, const QModelIndex &parent = QModelIndex()) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QVariant headerData(int section, Qt::Orientation o, int role) const override;
    bool hasChildren(const QModelIndex &parent = QModelIndex()) const override;
    // [ui-k] column -1 = the order the transfers were added in. Live updates keep the list sorted: new
    // rows are inserted at their place, changed ones move at most once per second, and not while
    // `hold` says that the list is in use (the page: the mouse is over the rows, a menu is open)
    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;
    int sortColumn() const { return m_sortColumn; }
    void setSortHold(std::function<bool()> hold) { m_sortHold = std::move(hold); }
    void setSortInterval(int ms);   // tests

    bool isUploads() const { return m_uploads; }
    int transferCount() const { return int(m_rows.size()); }
    const mx::TransferInfo &transferAt(int row) const { return m_rows.at(row); }
    int rowOfId(const QString &id) const { return m_rowOfUid.value(m_uidOfId.value(id, 0), -1); }
    bool isSourceRow(const QModelIndex &i) const { return i.isValid() && i.internalId() != 0; }
    mx::TransferInfo transferFor(const QModelIndex &i) const;   // the file row's transfer (also for source rows)
    mx::TransferSource sourceFor(const QModelIndex &i) const;

    // [ui-l] the numbers behind trafficColumns(), by transfer id (the page asks for them while they are shown)
    void setTraffic(const QHash<QString, mx::FileTraffic> &traffic);

    // "<n> downloads from <u> users at <b> bytes per second total"
    QString summaryText() const;

    // direct feeding (tests); normally connected to the service signals
    void addTransfer(const mx::TransferInfo &t);
    void updateTransfer(const mx::TransferInfo &t);
    void removeTransfer(const QString &id);

public slots:
    void reload();

private:
    QVariant fileData(const mx::TransferInfo &t, int col, int role) const;
    QVariant sourceData(const mx::TransferInfo &t, const mx::TransferSource &s, int col, int role) const;
    QVariant uploadData(const mx::TransferInfo &t, int col, int role) const;
    QVariant trafficData(const mx::TransferInfo &t, int col, int role) const;   // [ui-l]
    int childCount(const mx::TransferInfo &t) const { return m_uploads ? 0 : int(t.sources.size()); }
    QString afsAeq(const mx::TransferInfo &t) const;
    int userCount(const mx::TransferInfo &t) const;
    QString networkText(const mx::TransferInfo &t) const;   // the Network / Speed column of a file row
    transfers::SortValue sortValue(const mx::TransferInfo &t, int column) const;
    bool rowLess(int a, int b) const;          // of two rows as they stand now
    static int compare(const transfers::SortValue &a, const transfers::SortValue &b, Qt::SortOrder order);
    bool inPlace(int row) const;
    int placeFor(const mx::TransferInfo &t) const;
    void renumber(int from);
    void resort();
    void scheduleSort();

    mx::TransferService *m_svc;
    mx::Settings *m_settings;
    bool m_uploads;
    QList<mx::TransferInfo> m_rows;
    QList<quintptr> m_uids;                    // [ui-k] of m_rows
    QHash<QString, quintptr> m_uidOfId;
    QHash<quintptr, int> m_rowOfUid;
    QHash<QString, mx::FileTraffic> m_traffic;   // [ui-l]
    quintptr m_nextUid = 1;
    int m_sortColumn = -1;
    Qt::SortOrder m_sortOrder = Qt::AscendingOrder;
    std::function<bool()> m_sortHold;
    QTimer *m_sortTimer;
};

} // namespace mx::ui
