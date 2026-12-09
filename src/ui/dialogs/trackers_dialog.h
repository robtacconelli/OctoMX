// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI [trk-1]: Transfers, "Edit Trackers...". One torrent: its trackers with state, changed in a
// list. Several torrents: one change for all of them, with a preview of what it does to each.
#pragma once

#include <functional>

#include <QtWidgets/QDialog>

#include "mx/services.h"

class QComboBox;
class QLineEdit;
class QPlainTextEdit;
class QStandardItemModel;
class QTimer;

namespace mx::ui {

class MxListView;
class PushButton;
class WrapLabel;

// Addresses, one per line, checked as they are typed
class TrackerInput : public QWidget {
    Q_OBJECT
public:
    explicit TrackerInput(bool one, QWidget *parent = nullptr);   // one: exactly one address
    void setAddress(const QString &url);                          // one
    QList<Tracker> trackers() const { return m_read.list; }
    bool ok() const;
signals:
    void changed();

private:
    void check();
    TrackerText m_read;
    QPlainTextEdit *m_text = nullptr;
    QLineEdit *m_line = nullptr;       // one address
    WrapLabel *m_note;
};

class EditTrackersDialog : public QDialog {
    Q_OBJECT
public:
    EditTrackersDialog(TransferService *ts, const TransferInfo &t, QWidget *parent = nullptr);
    void accept() override;

private:
    void onTrackers(const QString &id, const TorrentTrackers &t);
    void change(const QList<Tracker> &list);   // by the user
    void fill();
    void updateButtons();
    void ask(bool replace);                    // Add... / Change...

    TransferService *m_ts;
    QString m_id, m_name;
    TorrentTrackers m_now;                     // what the user's list started from
    QList<Tracker> m_list;
    bool m_loaded = false, m_changed = false, m_reset = false;
    WrapLabel *m_private;
    MxListView *m_view;
    QStandardItemModel *m_model;
    PushButton *m_add, *m_change, *m_remove, *m_up, *m_down, *m_resetButton, *m_ok;
};

class EditManyTrackersDialog : public QDialog {
    Q_OBJECT
public:
    enum Way { Add = 0, Remove, Replace, Whole };
    // [iss-3] skipped: selected downloads that are no torrents (named in the first line, left as they are)
    EditManyTrackersDialog(TransferService *ts, const QList<TransferInfo> &torrents, QWidget *parent = nullptr, int skipped = 0);
    void accept() override;

private:
    struct Row { QString id, name; TorrentTrackers now; bool loaded = false; };
    void onTrackers(const QString &id, const TorrentTrackers &t);
    void fillKnown();
    void preview();
    QList<Tracker> result(const Row &r) const;   // its list after the change

    TransferService *m_ts;
    QList<Row> m_rows;
    int m_way = Add;
    TrackerInput *m_list, *m_with;             // Add / Whole; Replace: the new address
    MxListView *m_known;                       // Remove
    QStandardItemModel *m_knownModel;
    QComboBox *m_old;                          // Replace
    MxListView *m_preview;
    QStandardItemModel *m_previewModel;
    WrapLabel *m_summary;
    PushButton *m_ok;
    QTimer *m_soon;
};

// Trackers of others in private torrents: the user is warned first. Yes = all, No = not the private
// ones (only offered for several torrents), Cancel. Tests set the hook instead of the box.
int askPrivateTrackers(QWidget *parent, const QStringList &names, const QStringList &hosts, bool several);
extern std::function<int(const QString &text)> s_privateTrackersHook;

} // namespace mx::ui
