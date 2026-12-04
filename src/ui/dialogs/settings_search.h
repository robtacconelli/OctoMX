// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: the search field of the Settings window [set-2].
//
// While the field has text, only the pages with matching settings stay in the tree and the matching
// settings of the open page are marked. Enter goes to the next match (and to its page), Tab then goes
// into that setting, Esc clears the field, Ctrl+F goes to it.
//
// Nothing is registered by hand: every search reads the texts of the pages as they are (labels, group
// titles, tool tips, choices, the schema label of the bound key), so a page or a setting added later is
// found without any change here. Only the other words for the same thing (synonymTable()) are a list.
#pragma once

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QStringList>
#include <QtWidgets/QWidget>

class QLineEdit;

namespace mx::ui {

class SettingsDialog;

// QString property of a label or button that belongs to the control of this setting key (the rows of
// the Advanced page): marked with the control, not a match of its own.
inline constexpr char kPartOfProp[] = "mxPartOf";

// The frame around a matching setting. It lies over `target`, follows it, and lets the mouse through.
class SearchMark : public QWidget {
    Q_OBJECT
public:
    explicit SearchMark(QWidget *target);
    QWidget *target() const { return m_target; }
    void setCurrent(bool on);
    bool isCurrent() const { return m_current; }

protected:
    void paintEvent(QPaintEvent *) override;
    bool eventFilter(QObject *o, QEvent *e) override;

private:
    void follow();
    QPointer<QWidget> m_target;
    bool m_current = false;
};

class SettingsSearch : public QObject {
    Q_OBJECT
public:
    SettingsSearch(SettingsDialog *dlg, QLineEdit *field);

    bool isActive() const { return m_active; }
    void clear();
    void next();                          // the next match, on this page or a following one (Enter)

    QStringList pages() const;            // pages with a match, in tree order
    QList<QWidget *> marked() const;      // the marked widgets of the open page
    QWidget *current() const;             // the control Enter went to

    // the words a user may type and the words the settings use: {"speed", "bandwidth rate"}
    static QList<QPair<QString, QStringList>> synonymTable();

protected:
    bool eventFilter(QObject *o, QEvent *e) override;

private:
    struct Match {
        QPointer<QWidget> control;
        QList<QPointer<QWidget>> marks;   // the control and its labels
        QString group;                    // radio buttons of one setting are one stop for Enter
    };
    struct PageMatches {
        QString id;
        QList<Match> matches;             // empty: only the page's name matches
    };
    void search(const QString &text);
    void markPage();
    void removeMarks();
    void reveal(QWidget *w);
    const PageMatches *matchesOf(const QString &id) const;

    SettingsDialog *m_dlg;
    QLineEdit *m_field;
    QList<PageMatches> m_found;
    QList<QPointer<SearchMark>> m_marks;
    QPointer<QWidget> m_current;
    bool m_active = false;
};

} // namespace mx::ui
