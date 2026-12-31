// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: the Shared Files page (UI_SPEC §3.2.1 / §8.3, references
// web/shared_files_page_columns_353.png, web/shared_files_page_353.png,
// web/menu_shared_files_folder_353.png).
//
// Row C: five thin buttons in the 682-px band, Share Folder / Unshare Folder / Refresh /
// Shared File Types / Scan For Media. Below, the black folder tree (SharedFilesModel): File Path /
// Size / Bitrate / Time / Freq. Status bar: "<n> files shared (<megs> megs)" and the hasher /
// rescan progress. Everything goes through mx::LibraryService, which persists the folders.
//
// [unshared-617] issue 76: what the user stopped sharing stays in the list as greyed rows (LibraryService::
// unsharedPaths()); their menu offers Share Again (and opening the file or folder), never Delete, Del ignores them.
// A selection of both kinds: Un-share acts on its shared rows, Share Again on its greyed ones. The context menu's Show
// sub menu (on rows and on the empty area) shows all rows (the default), only the shared ones or only the greyed ones,
// kept in ui/sharedShow; the status bar says it when not all are shown, its count is of the shared files only.
//
// [hashview-618] Show, after a line: only the hashed files, only the files waiting to be hashed (the one being read now
// says "Hashing" in its Published cell). The list follows the hashing in place: the reload timer gives the library's
// lists to SharedFilesModel::updateFiles(), rows move in or out one by one, the selection, the expanded folders and
// the row at the top of the view stay; anything else than new records of the same files rebuilds as before.
#pragma once

#include <QtCore/QSet>

#include <functional>

#include "mx/types.h"
#include "ui/pages/page.h"

class QMenu;
namespace mx { struct TorrentOrigin; }
class QTimer;

namespace mx::ui {

class BundleFilesDialog;
class MxListView;
class SharedFilesModel;
class SharedProxy;
class ThinButton;

class SharedPage : public Page {
    Q_OBJECT
public:
    SharedPage(mx::Core *core, MainWindow *mw, QWidget *parent = nullptr);

    QStringList statusFields() const override;
    void saveState() override;
    bool scriptCommand(const QString &verb, const QStringList &args, QString *error) override;
    // [unshared-617] Show: which rows the list shows (kept in ui/sharedShow)
    void setShow(int show);   // SharedFilesModel::Show
    int show() const { return m_show; }

    MxListView *list() const { return m_list; }
    SharedFilesModel *model() const { return m_model; }

    void shareFolder();                 // "Share Folder": Browse for Folder dialog
    void showUnshareMenu();             // "Unshare Folder": menu of the shared folders
    void wireFolderNets();              // [net-611] shared_nets.h
    void showFileTypes();
    void scanForMedia();
    void showContextMenu(const QModelIndex &viewIndex, const QPoint &globalPos);
    void reload();                      // rebuild the tree from the service now
    void showPublished(const QString &path, bool folder);   // [pubview] "Where Is This Shared?"
    void sortByPublished();             // [pubview] fetch every file's answer in steps, then sort
    // [ui-j] Delete File... / Delete Folder... (context menu, Del): the selected rows, or `only`
    void deleteSelected(const QStringList &only = QStringList());
    // tests: replaces the message box of a refused or failed delete
    static std::function<void(const QString &title, const QString &text)> s_messageHook;
    static std::function<bool(BundleFilesDialog *)> s_filesHook;   // [after-files] tests: answer the window (false = Cancel)
    // [hashview-618] tests: the lists in place of the library's (a library of 50,000 files without a disk)
    struct Content {
        QList<mx::SharedFolder> roots;
        QList<mx::SharedFile> files;
        QList<mx::UnsharedPath> unshared;
    };
    static std::function<Content()> s_contentHook;
    void refresh();                     // [hashview-618] the reload timer: in place when it can be, else reload()
    qint64 lastRefreshMs() const { return m_lastRefreshMs; }   // tests: how long the last refresh() or reload() took
    bool lastRefreshInPlace() const { return m_lastInPlace; }

    // [del-611] the shared files the list shows in this folder and below it (a Delete Folder takes only these); [unshared-617]
    // round 2: first: the first one only (a folder row that shows none has no Delete)
    QStringList shownSharedFiles(const QString &folderKey, bool first = false) const;
    struct DeleteRule {   // [unshared-617] round 3: see deleteRule()
        QSet<QString> shows;        // folders that show a shared file in them or below them
        QSet<QString> holdsGreyed;  // folders that hold a greyed row in them or below them
        bool allows(const QString &folderKey) const;
    };
    DeleteRule deleteRule() const;

protected:
    void resizeEvent(QResizeEvent *) override;
    void showEvent(QShowEvent *e) override;

private:
    void launch(bool open, const QString &path);   // [ui-e]
    // [after-files] Other Files Of This Torrent...
    void addOtherTorrentFiles(QMenu *menu, const QString &path, int n);
    void addShowMenu(QMenu *menu);      // [unshared-617]
    void applyShow();                   // [unshared-617] ui/sharedShow changed
    void otherTorrentFiles(const mx::TorrentOrigin &o);
    void rebuild(const Content &c);     // [hashview-618] reload() with these lists
    Content content() const;
    void scheduleReload();
    void reloadSoon();                  // [hash-1] after something the user did
    void updatePause();
    void placeButtons();
    void unshareFolderKey(const QString &key);
    void activate(const QModelIndex &viewIndex);
    void message(const QString &title, const QString &text);   // [ui-j]
    QList<ThinButton *> m_buttons;
    MxListView *m_list;
    SharedFilesModel *m_model;
    SharedProxy *m_proxy;
    QTimer *m_reloadTimer;
    ThinButton *m_pause;                // [hash-1]
    QTimer *m_publishTimer;             // [pubview] draws the Published column again
    int m_show = 0;                     // [unshared-617] SharedFilesModel::Show
    bool m_hashing = false;
    qint64 m_lastRefreshMs = 0;         // [hashview-618]
    bool m_lastInPlace = false;
    bool m_stale = false;               // the list changed while the page was not visible
    QString m_scan;                     // "Hashing 12 of 340: foo.mp3"
};

} // namespace mx::ui
