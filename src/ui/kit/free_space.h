// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: [ui-l] the free space of the disk a folder is on, read in a thread of its own: a network
// drive that does not answer never holds up the window (nor the end of the program).
#pragma once

#include <QtCore/QString>

#include <atomic>
#include <memory>

namespace mx::ui {

class FreeSpace {
public:
    void read(const QString &folder);      // starts a reading; nothing while the last one is not back
    qint64 bytes() const;                  // of the last reading that came back; -1 = not known
    bool isReading() const { return m_last && m_last->busy; }

private:
    struct Reading {
        std::atomic<bool> busy{true};
        std::atomic<qint64> bytes{-1};
    };
    QString m_folder;
    std::shared_ptr<Reading> m_last;
    mutable qint64 m_bytes = -1;
};

// The bytes a program may still write to the disk of `folder` (of the nearest folder above it when it
// does not exist yet); -1 = not known. Reads the disk: never call it in the GUI thread.
qint64 freeBytesOf(const QString &folder);

} // namespace mx::ui
