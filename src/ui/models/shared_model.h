// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: model of the Shared Files page (UI_SPEC §3.2.1, reference
// web/shared_files_page_columns_353.png, web/menu_shared_files_folder_353.png).
//
// Top-level rows = one row per folder that holds shared files (full path with a trailing
// separator, small yellow folder icon), sorted by path, exactly as WinMX 3.53 lists
// "C:\MX Shared\", "C:\MX Shared\Artist 1\" ... Shared roots without files of their own are listed
// too (without an expander). Expanding a folder shows its files: File Path (name) / Size / Bitrate
// / Time / Freq. Files the hasher has not finished yet are drawn in the inactive gray.
//
// The model is rebuilt from mx::LibraryService (folders() + files()) with setContent(); the page
// keeps expansion and selection across rebuilds. SharedProxy sorts by ItemRole::SortRole.
//
// [unshared-617] issue 76: what the user stopped sharing (LibraryService::unsharedPaths()) stays in the list as greyed
// rows (the list's inactive colour, slanted, a tool tip that says it is not shared): a file in its folder (name, size;
// the columns that need its hashes empty), a sub folder as one folder row without children. fileAt() is null for them
// (nothing that needs a shared file reaches them), isUnsharedRow() tells them. A path the user shared again and the
// library has not listed yet is a shared file waiting for its hashes. The counts (fileCount, totalBytes, hashedCount,
// a folder's tool tip) are of the shared files only, whatever is shown. Show: all rows, only the shared ones (the list
// as before 6.17), only the greyed ones (with the folders they are in).
//
// [hashview-618] Show also by the library's own pass: only the hashed files (SharedFile::hashed, they can be offered),
// only the files waiting to be hashed (the file being read now among them, its Published cell says "Hashing"), each
// in its folder; a folder row only where such a file is. The greyed rows are in neither: their record
// (mx::UnsharedPath) carries no hashes. updateFiles() takes the library's lists again in place when only the records
// changed (hashing went on): rows move in or out one by one (no reset, the view keeps its selection and place), else
// it answers false and setContent() rebuilds. A child row names its folder by the folder's id (stable while rows of
// folders come and go), never by the folder's row.
//
// [pubview] the Published column: per network a mark whose form tells the state (ui/publish_texts.h), the words in
// its tool tip. Asked lazily: a file row asks the library (LibraryService::publishInfo, a few calls per network)
// when it is drawn or pointed at, and keeps the answer kPublishFreshMs; a folder row shows the totals of the
// folder and its sub folders (folderPublishInfo: counted off the window's thread, in steps, publishTotalsReady
// redraws the row). Nothing goes over all files at once: sorting by the column first fetches every file's
// answer in steps of kPublishStep files per turn of the event loop (prepareSort), then sorts the cached values.
#pragma once

#include <QtCore/QAbstractItemModel>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QSortFilterProxyModel>
#include <functional>

#include "mx/publish_info.h"
#include "mx/types.h"

namespace mx::ui {

namespace shared {
enum Column { Path = 0, Size, Bitrate, Time, Freq, Published, ColumnCount };
// "/home/x/MX Shared" style key for a directory (forward slashes, no trailing slash)
QString dirKey(const QString &path);
// native display form with trailing separator ("C:\MX Shared\")
QString displayDir(const QString &dirKey);
} // namespace shared

class SharedFilesModel : public QAbstractItemModel {
    Q_OBJECT
public:
    explicit SharedFilesModel(QObject *parent = nullptr);

    QModelIndex index(int row, int column, const QModelIndex &parent = QModelIndex()) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    bool hasChildren(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QVariant headerData(int section, Qt::Orientation o, int role) const override;

    enum class Show { All = 0, Shared, Unshared, Hashed, Waiting };   // [unshared-617] [hashview-618] Hashed, Waiting
    static constexpr Show kLastShow = Show::Waiting;
    static QString showId(Show s);                   // "all", "shared", "unshared", "hashed", "waiting" (ui/sharedShow)
    static Show showFromId(const QString &id);       // anything else: All

    // Rebuild everything (model reset).
    void setContent(const QList<mx::SharedFolder> &roots, const QList<mx::SharedFile> &files,
                    const QList<mx::UnsharedPath> &unshared = {}, Show show = Show::All);
    // [hashview-618] the same lists again with new records of the same files (same roots, same greyed rows, the same
    // files in the same order): the rows that changed are redrawn, under Hashed / Waiting they move in or out (a folder
    // row comes or goes with its first or last such file); false, and nothing changed: anything else (setContent)
    bool updateFiles(const QList<mx::SharedFolder> &roots, const QList<mx::SharedFile> &files,
                     const QList<mx::UnsharedPath> &unshared, Show show, int *changedFiles = nullptr);
    // [hashview-618] the file the library reads now (scanProgress: its path, or its name: the real library gives the
    // name; a name more than one waiting file has marks none); empty: none
    void setHashingNow(const QString &file);
    bool isHashingNow(const QModelIndex &i) const;

    bool isFolderRow(const QModelIndex &i) const { return i.isValid() && i.internalId() == 0; }
    // [unshared-617] a greyed row: a file or folder the user stopped sharing
    bool isUnsharedRow(const QModelIndex &i) const;
    QString unsharedPath(const QModelIndex &i) const;   // its path as the library gave it (empty: not a greyed row)
    int unsharedCount() const { return int(m_grey.size()); }   // greyed files and folders, whatever is shown
    const QList<mx::UnsharedPath> &unsharedList() const { return m_grey; }   // [unshared-617] round 3: the same
    Show show() const { return m_show; }
    // folder key of a folder row, or of the folder a file row belongs to
    QString folderKey(const QModelIndex &i) const;
    bool isSharedRoot(const QModelIndex &i) const;      // folder row that is a shared root
    const mx::SharedFile *fileAt(const QModelIndex &i) const;
    QModelIndex folderIndex(const QString &dirKey) const;
    QModelIndex fileIndex(const QString &path) const;
    int folderCount() const { return int(m_folders.size()); }
    int fileCount() const { return int(m_files.size()); }
    qint64 totalBytes() const { return m_total; }
    int hashedCount() const { return m_hashed; }
    // the shared root that contains `dirKey` (empty if none)
    QString rootOf(const QString &dirKey) const;
    QStringList filesInFolder(const QString &dirKey) const;   // paths

    // [pubview] where the answers come from (the page: the core's library; tests: their own)
    using FileSource = std::function<QList<mx::PublishInfo>(const QString &path)>;
    using FolderSource = std::function<QList<mx::PublishTotals>(const QString &folder)>;
    void setPublishSource(FileSource file, FolderSource folder);
    // [net-611] a folder row's Path text and the tool tip lines of the networks switched off for it (the page gives
    // them: SharedNets); netMarksChanged() when the choices changed
    using NetText = std::function<QString(const QString &dirKey, const QString &shown)>;
    using NetTip = std::function<QString(const QString &dirKey)>;
    void setNetMarks(NetText text, NetTip tip) { m_netText = std::move(text); m_netTip = std::move(tip); }
    void netMarksChanged();
    static constexpr int kPublishFreshMs = 5000;
    static constexpr int kPublishStep = 250;
    QList<mx::PublishInfo> publishOf(const QString &path) const;      // cached, asked again when older
    QList<mx::PublishTotals> publishOfFolder(const QString &dirKey) const;
    void folderTotalsReady(const QString &folder);                     // redraws that folder's cell
    // fetches every file's answer in steps, then calls done (sorting by the column); a second call replaces done
    void prepareSort(std::function<void()> done);
    bool sortPending() const { return m_sortNext >= 0; }
    qint64 publishCalls() const { return m_pubCalls; }                 // tests: file answers asked
    qint64 folderCalls() const { return m_folderCalls; }
    int largestPublishStep() const { return m_largestStep; }

private:
    struct PubFile { QList<mx::PublishInfo> infos; qint64 at = 0; };
    struct PubFolder { QList<mx::PublishTotals> totals; qint64 at = 0; };
    QVariant publishData(const QString &key, bool folder, int role) const;
    void sortStep();
    FileSource m_pubFile;
    FolderSource m_pubFolder;
    mutable QHash<QString, PubFile> m_pubFiles;
    mutable QHash<QString, PubFolder> m_pubFolders;
    mutable qint64 m_pubCalls = 0, m_folderCalls = 0;
    QElapsedTimer m_clock;
    int m_sortNext = -1;                                    // the next file prepareSort() asks for; -1: none runs
    int m_largestStep = 0;
    std::function<void()> m_sortDone;

    struct Folder {
        int id = -1;          // [hashview-618] stable while the model lives (child rows: internalId() == id + 1)
        QString key;          // dirKey()
        QString display;      // native, trailing separator
        QList<int> files;     // indexes into m_files (the shared files: counts and sizes)
        QList<int> kids;      // [unshared-617] the rows below it in their order: >= 0 m_files, < 0 m_grey (-1 - index)
        bool root = false;
        bool offline = false;  // [iss-47] B6 a shared folder that is not there now
        int grey = -1;        // [unshared-617] an unshared folder: its index into m_grey
        qint64 bytes = 0;
    };
    const mx::UnsharedPath *greyAt(const QModelIndex &i) const;
    // [hashview-618] the folder a child row is in (by its id); a folder row's own row
    const Folder &folderOf(const QModelIndex &child) const { return m_folders.at(m_rowOfId.at(int(child.internalId() - 1))); }
    bool listed(const mx::SharedFile &f) const;          // a row under the Show (greyed rows aside)
    bool kidLess(int a, int b) const;                    // the order of the rows in a folder
    void fileChanged(int fi);                            // [hashview-618] updateFiles: its row redrawn
    void renumberFrom(int row);                          // m_rowOfId, m_rowOfDir after a folder row came or went
    int findHashing() const;
    QVariant greyData(const mx::UnsharedPath &u, bool folderRow, int col, int role) const;
    QList<mx::SharedFile> m_files;
    QList<mx::UnsharedPath> m_grey;   // [unshared-617]
    Show m_show = Show::All;
    QList<Folder> m_folders;
    QHash<QString, int> m_rowOfDir;
    QHash<QString, int> m_fileOfPath;
    QStringList m_roots;      // dir keys of the shared roots
    QSet<QString> m_offlineRoots;                 // [hashview-618] of them, those not there now
    QList<int> m_rowOfId;                         // [hashview-618] a folder's row by its id (-1: gone)
    QHash<QString, QList<int>> m_allOfDir;        // [hashview-618] under Hashed / Waiting: every shared file per folder
    QList<QPair<QString, bool>> m_inRoots;        // [hashview-618] what setContent() was given (updateFiles compares)
    QList<mx::UnsharedPath> m_inUnshared;
    int m_libFiles = 0;                           // [hashview-618] m_files: the library's, then those shared again
    QString m_hashingName;                        // [hashview-618] setHashingNow()
    int m_hashingFile = -1;                       // its index into m_files (-1: none)
    NetText m_netText;        // [net-611]
    NetTip m_netTip;
    qint64 m_total = 0;
    int m_hashed = 0;
};

class SharedProxy : public QSortFilterProxyModel {
    Q_OBJECT
public:
    explicit SharedProxy(QObject *parent = nullptr);

protected:
    bool lessThan(const QModelIndex &a, const QModelIndex &b) const override;
};

} // namespace mx::ui
