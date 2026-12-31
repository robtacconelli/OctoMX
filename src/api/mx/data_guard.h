#pragma once

// [ghost-618] issue 73: file data is received for a download only while a row for it is in Transfers. The doors through
// which file data arrives (BitTorrent's worker, the engine's sources) ask their own owner whether the row is there (the
// engine's list, the rows the engine tells the torrent backend); what they block is said here: one WARNING line an item
// at its first block, then at most one every 10 minutes with the count of the blocks between, a greppable start:
//
//   blocked: data for something that is not in Transfers: <network>, <kind>, <id8>; came: <origin>;
//   before the block: <N> bytes; done: <action>; state: <fields>[; <K> more blocks in the last 10 min]
//
// No name and no path is in a line (an id's first 8 hex, kinds of folders). The lines of this run and the counts of the
// last 7 days (<profile>/data-without-transfer.json) are a section of the problem report. Nothing is deleted by the
// guard: it blocks, holds and says so.
//
// Not file data and outside the rule: the update package, Web index answers, server and node lists, the DHT, torrent
// metadata (ut_metadata, magnet probes), trackers, hash and AICH recovery data.

#include <QtCore/QString>
#include <QtCore/QStringList>

namespace mx::dataguard {

struct Block {
    QString network;   // "BitTorrent", "eD2k", ...
    QString kind;      // "torrent without a row (kept seed)", "part file without a row", ...
    QString id;        // a btih or a download id: only its first 8 characters are written
    QString origin;    // "restored at start from its record", "added this run", "not known"
    qint64 bytes = 0;  // what arrived for it before the block (as far as known)
    QString action;    // "upload only now, its files kept", ...
    QString state;     // "rowless note no, complete yes, folder: incoming"
};

// thread-safe; returns true when a line was written now (false: counted, said later)
bool blocked(const Block &b);

// the counter file (<profile>/data-without-transfer.json); none: the counts of this run only
void setProfileDir(const QString &profileDir);
// r2 the counter file now, through the disk writer (a clean close: RealCore::shutdown, before the writer's flush)
void flush();

// the problem report's section: this run's lines (at most 30), then the counts of the last 7 days. Empty: nothing ever
QString reportText();

// tests: what was said in this run, and a fresh start
QStringList linesThisRun();
void resetForTest();

// a folder as a kind for the line: "under Streams", "incoming", "temp", "elsewhere" (by the folders given)
QString folderKind(const QString &path, const QString &streams, const QString &incoming, const QString &temp);

} // namespace mx::dataguard
