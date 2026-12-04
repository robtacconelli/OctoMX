// SPDX-License-Identifier: GPL-3.0-or-later
// [crash-1] "Problem Report": the whole text of a report, editable, for the user to copy, save or paste
// into a new issue on the project page himself. OctoMX sends nothing. Opened by the notice after a
// session that was not closed properly, and by Help, Problem Report... at any time.
#pragma once

#include <QtCore/QDateTime>
#include <QtWidgets/QDialog>

#include <functional>

class QCheckBox;
class QPlainTextEdit;

namespace mx {
class Core;
}

namespace mx::ui {

class StaticText;

class ProblemReportDialog : public QDialog {
    Q_OBJECT
public:
    // afterUncleanStop: about the session before this one; its log lines end before `sessionStart`
    ProblemReportDialog(mx::Core *core, bool afterUncleanStop, const QDateTime &sessionStart = {}, QWidget *parent = nullptr);

    static ProblemReportDialog *open(mx::Core *core, QWidget *parent, bool afterUncleanStop = false, const QDateTime &sessionStart = {});

    QString reportText() const;

    // tests: replace the save file dialog / the browser
    static std::function<QString(QWidget *, const QString &suggested)> s_saveHook;
    static std::function<void(const QString &url)> s_openUrlHook;

private:
    void showLog(bool on);
    void copyReport();
    void saveReport();
    void openGitHub();

    mx::Core *m_core;
    QPlainTextEdit *m_text = nullptr;
    QCheckBox *m_log = nullptr;
    StaticText *m_note = nullptr;
    QDateTime m_logEnd;
    bool m_crash = false;
};

} // namespace mx::ui
