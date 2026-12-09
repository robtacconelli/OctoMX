// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI [iss-3]: the rule of every context menu of a list with a multiple selection (UI_SPEC
// "Menus of a multiple selection"): a right click on a selected row keeps the selection and every
// entry acts on all selected rows; an entry that can only work on one row is greyed while several are
// selected, with a tool tip that says so; a check mark shows "all of them have it".
//
// Each entry of such a menu records what it acts on, so a test can walk the menu (and an entry added
// later without the rule fails it):
//   targets(a, keys)  the entry acts on these rows (their keys: transfer ids, file paths, user keys ...)
//   oneRow(a, n)      the entry works on one row only: greyed while n > 1 rows are selected
//   notRows(a)        the entry is about the list or the program, not about the rows (Paste Link, Add ...)
#pragma once

#include <QtCore/QString>
#include <QtCore/QStringList>

class QAction;
class QMenu;

namespace mx::ui::selmenu {

inline constexpr const char *kTargets = "mxTargets";   // QStringList
inline constexpr const char *kOneRow = "mxOneRow";     // bool
inline constexpr const char *kNotRows = "mxNotRows";   // bool

void targets(QAction *a, const QStringList &keys);
// greys the entry while more than one row is selected, with the tool tip "Works on one item at a time ..."
void oneRow(QAction *a, int selectedCount);
void notRows(QAction *a);
// every entry of a menu (and of its submenus) gets the same targets (a submenu whose entries all act
// on the same rows: Priority, I2P, AFS ...); entries that already have a rule keep it
void targetsAll(QMenu *m, const QStringList &keys);
// the tool tip of a greyed one-row entry
QString oneRowTip(int selectedCount);
// "for 3 downloads" style suffix of a question or dialog title: "(3 items)"
QString itemsNote(int n);

} // namespace mx::ui::selmenu
