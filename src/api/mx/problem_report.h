// SPDX-License-Identifier: GPL-3.0-or-later
// [crash-1] The text of a problem report: what the report window shows, the user edits and sends
// himself (ui/dialogs/problem_report_dialog.h). Nothing here sends anything.
//
// What can be in it: the crash file (only lines of its known form), the system, the state of each
// network, the changed settings, and, when the user asks for them, the last log lines. Never: tokens,
// passwords, the screen name, paths. In log lines everything that is not a word of OctoMX's own
// messages (log_words.h) is replaced, so a file name, a person, a search, an address or a link does
// not have to be recognised as one.
#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QHash>
#include <QtCore/QStringList>
#include <QtCore/QUrl>

namespace mx {
class Core;
class NetworkService;
class Settings;
}

namespace mx::report {

// Replaces personal data in log lines. The same text gets the same number in one report: "<text 3>".
class Scrubber {
public:
    // known: names to replace as a whole, in any case (files in the lists, users, searches, ...)
    explicit Scrubber(const QStringList &known = {});
    QString line(const QString &logLine);       // "2026-12-04 14:22:01.123 I mx.core: message"
    QString message(const QString &text);

private:
    QString placeholder(const QString &kind, const QString &original);
    QStringList m_known;                        // longest first
    QHash<QString, int> m_numbers;
};

// The lines of a crash file that have the form the crash handler writes; anything else is left out.
QString crashText(const QString &crashFile);
// One line per network: state and number of peers (no addresses, no server names).
QString networksText(const NetworkService *network);
// One line per changed setting: its name, with the value where that is a switch, a number or a choice.
QString settingsText(const Settings *settings);
// The last log lines (not older than needed, across one rotation) written before `before`.
QStringList lastLogLines(const QString &profileDir, int count, const QDateTime &before = {});
// File names, people and searches OctoMX knows right now.
QStringList knownNames(Core *core);

// The report without log lines. crashFile = the text of the crash file, empty = no crash to report.
QString text(Core *core, const QString &crashFile, bool uncleanStop);
// The part "Last log lines" (with its heading, kLogHeading), replaced as described above.
QString logText(Core *core, const QDateTime &before = {});
extern const char *const kLogHeading;

// The project's "new issue" page with a title and a short text. The report is not in the address: the
// user pastes it.
QUrl issueUrl(bool crash);

} // namespace mx::report
