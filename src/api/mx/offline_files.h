// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: [iss-47] B6 the shared files whose folder is offline: not there at the library's last look (a disk that is
// not connected). They are left out of setSharedFiles() like unshared files, but they come back as they were: a network
// that keeps something of its own for a shared file (BitTorrent: the torrent of a shared file it seeds) keeps it while
// the file is offline, offers nothing of it, and offers it again when the file is back in the list.
// [seedkeep-617] Also the files missing below a shared folder that is there (LibraryAccess::awayFiles(): a drive not
// mounted under a folder that stays, files moved out for a while), for the 90 days the library keeps their rows; not a
// file the user unshared. A file back with another size or time is not the file that was kept.
// A plugin implements this beside NetworkPlugin; the core finds it with dynamic_cast and calls it before the
// setSharedFiles() that leaves the files out.
#pragma once

#include <QtCore/QStringList>

namespace mx {

class OfflineFilesSink {
public:
    virtual ~OfflineFilesSink() = default;
    // every offline file now ([seedkeep-617] and every away one), as the library spells its path (an empty list: none)
    virtual void setOfflineFiles(const QStringList &paths) = 0;
    // [seedkeep-617] of those, the ones away below a shared folder that is there (not of a folder offline), told just
    // before setOfflineFiles(): a network may keep less for them (BitTorrent: a torrent without its row ends, as before)
    virtual void setAwayFiles(const QStringList &paths) { Q_UNUSED(paths) }
};

} // namespace mx
