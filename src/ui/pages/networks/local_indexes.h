// SPDX-License-Identifier: GPL-3.0-or-later
// [localidx-618] The question about web search indexes of the user's files that send their requests only to this
// computer or its network (ServerEntry::localAsk). The core keeps such an index off until the user said yes to it once,
// here; the answer is for the definition as it is (NetworkService::answerLocalIndexes). Asked on the window's thread
// only: at the start once the main window is on the screen, when such an index appears, and at Switch On of one that
// waits (ServerActions::connectRows). Several at once are one question that names them (up to 10), never a box each.
#pragma once

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QTimer>

#include "mx/types.h"

class QWidget;

namespace mx {
class Core;
class NetworkService;
}

namespace mx::ui {

class LocalIndexQuestion : public QObject {
    Q_OBJECT
public:
    // watches the web indexes of `core` and asks about those that wait (LocalAsk::AskNow) while `window` is on the screen
    // (shown, not minimized, no other window of OctoMX waiting for an answer, no quit begun)
    LocalIndexQuestion(mx::Core *core, QWidget *window);

    // the question about these rows, one box (object name "localIndexQuestion", plain text); No is the default button
    // and the Escape button (Esc and the window's close button answer no). None: closed without a button (a quit began)
    enum class Answer { Yes, No, None };
    static QString questionText(const QList<mx::ServerEntry> &rows);
    static QString shownIndex(const mx::ServerEntry &e);   // its name and where its requests go: "Name (host:port)"
    static Answer ask(QWidget *parent, const QList<mx::ServerEntry> &rows);
    // the question, then its answer given to the core for exactly these rows as they were asked about (None: nothing)
    static Answer askAndAnswer(QWidget *parent, mx::NetworkService *s, const QList<mx::ServerEntry> &rows);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void check();

    mx::Core *m_core;
    QPointer<QWidget> m_window;
    QTimer m_timer;
    bool m_asking = false;
    QSet<QString> m_asked;   // id and key of what this session asked about: never twice, whatever the core did with it
};

} // namespace mx::ui
