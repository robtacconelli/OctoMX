// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: [ui-l] the folder of one download, chosen when it starts (an extra choice: without it a
// download goes to the incoming folder as always). "Download To" in the Search menu, "Open Torrent File
// To" in the Transfers menu and the boxes in the File Download and Add Link dialogs all come here. The
// folders used last are kept (ui/saveFolders, newest first).
#pragma once

#include <QtWidgets/QComboBox>

#include <functional>

class QMenu;

namespace mx {
class Settings;
}

namespace mx::ui {

namespace savefolder {

QStringList recent(mx::Settings *s);
void remember(mx::Settings *s, const QString &folder);
// the folder chooser; empty = cancelled
QString choose(QWidget *parent, mx::Settings *s);
// a sub menu: the folders used last and "Choose Folder..."
QMenu *addMenu(QMenu *menu, const QString &title, const QString &toolTip, QWidget *parent, mx::Settings *s,
               std::function<void(const QString &folder)> chosen);
// The check before a download of `bytes` (0 = not known) starts into `folder`: it is there, files can be
// written in it and they fit. Done outside the GUI thread, then `start` runs; a folder that cannot be used
// is explained and nothing starts, a full one is asked about. An empty folder (the incoming folder) starts
// at once, without a check.
void startChecked(QWidget *parent, mx::Settings *s, const QString &folder, qint64 bytes, std::function<void()> start);
qint64 sizeInLink(const QString &link);   // magnet: xl=, ed2k://|file|name|size| (0 = it does not say)

// tests: the answer of the folder chooser, and of the box (question: 0 = "cannot be used", 1 = "does not fit")
extern std::function<QString(QWidget *parent)> s_chooseHook;
extern std::function<bool(int question, const QString &text)> s_boxHook;

} // namespace savefolder

// The box in the dialogs: "Incoming folder", the folders used last, "Choose another folder...".
class SaveFolderBox : public QComboBox {
    Q_OBJECT
public:
    explicit SaveFolderBox(mx::Settings *s, QWidget *parent = nullptr);
    QString folder() const;                    // empty = the incoming folder
    void setFolder(const QString &folder);

private:
    void pick(int index);
    mx::Settings *m_settings;
    int m_last = 0;
};

} // namespace mx::ui
