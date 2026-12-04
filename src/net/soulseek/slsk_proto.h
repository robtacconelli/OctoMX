// SPDX-License-Identifier: GPL-3.0-or-later
// Soulseek: packing, message frames, obfuscation and the parsers of everything that comes from
// other users. No sockets in here. Every length is checked against the bytes that are really there
// before anything is allocated, every list has an upper limit.
// Protocol: doc/SLSKPROTOCOL.md of Nicotine+ (obfuscation: the documentation of aioslsk).
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QLoggingCategory>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <functional>

#include "mx/types.h"

Q_DECLARE_LOGGING_CATEGORY(lcSlsk)

namespace mx::slsk {

// ---- message codes
namespace srv {
enum Code : quint32 {
    Login = 1, SetWaitPort = 2, GetPeerAddress = 3, WatchUser = 5, UnwatchUser = 6, GetUserStatus = 7,
    ConnectToPeer = 18, MessageUser = 22, MessageAcked = 23, FileSearch = 26, SetStatus = 28, ServerPing = 32,
    SharedFoldersFiles = 35, GetUserStats = 36, Relogged = 41, AdminMessage = 66, HaveNoParent = 71,
    EmbeddedMessage = 93, AcceptChildren = 100, PossibleParents = 102, WishlistSearch = 103,
    WishlistInterval = 104, SendUploadSpeed = 121, BranchLevel = 126, BranchRoot = 127,
    ResetDistributed = 130, ExcludedSearchPhrases = 160, CantConnectToPeer = 1001
};
}
namespace peer {
enum Code : quint32 {
    SharesRequest = 4, SharesResponse = 5, SearchResponse = 9, UserInfoRequest = 15, UserInfoResponse = 16,
    FolderRequest = 36, FolderResponse = 37, TransferRequest = 40, TransferResponse = 41, QueueUpload = 43,
    PlaceInQueueResponse = 44, UploadFailed = 46, UploadDenied = 50, PlaceInQueueRequest = 51
};
}
namespace dist {
enum Code : quint8 { Ping = 0, Search = 3, BranchLevel = 4, BranchRoot = 5, Embedded = 93 };
}

// ---- packing (little endian)
class Writer {
public:
    Writer &u8(quint8 v) { d.append(char(v)); return *this; }
    Writer &u32(quint32 v);
    Writer &u64(quint64 v);
    Writer &str(const QByteArray &s) { u32(quint32(s.size())); d.append(s); return *this; }
    Writer &str(const QString &s) { return str(s.toUtf8()); }
    QByteArray d;
};

class Reader {
public:
    explicit Reader(const QByteArray &data, int from = 0) : m_d(data), m_pos(from), m_ok(from <= data.size()) {}
    bool ok() const { return m_ok; }
    bool atEnd() const { return m_pos >= m_d.size(); }
    qsizetype left() const { return m_ok ? m_d.size() - m_pos : 0; }
    quint8 u8();
    quint16 u16();
    quint32 u32();
    quint64 u64();
    // A string longer than maxLen or than the bytes left makes the reader fail (nothing is allocated).
    QByteArray bytes(int maxLen = 64 * 1024);
    // UTF-8, or Latin-1 when the bytes are not valid UTF-8 (older clients); *latin1 tells which
    QString str(int maxLen = 4096, bool *latin1 = nullptr);
private:
    bool need(qsizetype n);
    const QByteArray &m_d;
    qsizetype m_pos;
    bool m_ok;
};

QString decodeText(const QByteArray &raw, bool *latin1 = nullptr);

// ---- frames
// Server and peer messages: u32 length, u32 code. Init and distributed messages: u32 length, u8 code.
QByteArray frame32(quint32 code, const QByteArray &body = QByteArray());
QByteArray frame8(quint8 code, const QByteArray &body = QByteArray());
// "Rotated" obfuscation: a random 4 byte key, then the message XORed with the key, which is rotated
// left by one bit before every 4 bytes. One key per message.
QByteArray obfuscate(const QByteArray &message, quint32 key);
QByteArray obfuscate(const QByteArray &message);
QByteArray deobfuscate(const QByteArray &data);   // with the 4 key bytes in front; "" when too short

// Cuts a byte stream into messages (code byte(s) included, without the length).
class FrameReader {
public:
    enum Result { More, Frame, Bad };
    void feed(const QByteArray &d) { m_buf.append(d); }
    void setObfuscated(bool on) { m_obf = on; }
    bool obfuscated() const { return m_obf; }
    // limit(code) = the longest message of that code taken; the code has `codeBytes` (1 or 4) bytes.
    // A message that says it is longer, or shorter than its code, is Bad: the connection is closed.
    Result next(int codeBytes, const std::function<qint64(quint32)> &limit, QByteArray *out);
    QByteArray takeRest() { QByteArray r; r.swap(m_buf); return r; }   // raw bytes (file connections)
    qsizetype buffered() const { return m_buf.size(); }
private:
    QByteArray m_buf;
    bool m_obf = false;
};

// ---- zlib. inflate() stops (and fails) when the result would be longer than maxOut
QByteArray deflateZ(const QByteArray &raw);
// (partial: what came before that limit counts, for a look at the beginning)
bool inflateZ(const QByteArray &z, qint64 maxOut, QByteArray *out, bool partial = false);

// ---- what other users send
struct File {
    QString path;              // '\\' separated; the folder is part of it
    bool    latin1 = false;    // the bytes were Latin-1: the path must be sent back the same way
    qint64  size = 0;
    int     bitrate = -1, duration = -1, sampleRate = -1;
};
struct SearchResponse {
    QString user;
    quint32 token = 0;
    QList<File> files;         // without the ones only shared with the user's friends
    bool    slotFree = false;
    quint32 speed = 0;         // bytes per second
    quint32 queue = 0;
};
// Who answers which search: reads only the first bytes, so an answer nobody asked for costs nothing
bool peekSearchResponse(const QByteArray &z, QString *user, quint32 *token);
// A longer list is cut at maxFiles (the fields after the list are then not known)
bool parseSearchResponse(const QByteArray &z, SearchResponse *out, int maxFiles = 1000);
// Every file carries its folder's name: the paths together are limited, not only their number
bool parseShares(const QByteArray &z, QList<File> *out, int maxFiles = 100000, qint64 maxChars = qint64(48) << 20);
struct UserInfo { QString description; quint32 uploadSlots = 0, queue = 0; bool free = false; };
bool parseUserInfo(const QByteArray &body, UserInfo *out);

void writeFile(Writer &w, const QByteArray &name, const mx::SharedFile &f);   // a file of our own list

// ---- small helpers
QByteArray encodePath(const QString &path, bool latin1);
QString baseName(const QString &path);                 // after the last '\\'
// Printable ASCII, 1 to 30 characters, no space at either end; *why = the reason for the user
bool validUserName(const QString &name, QString *why = nullptr);
QStringList wordsOf(const QString &text);              // lower case words of letters and digits
// What the server is asked: punctuation becomes spaces, "-word" (leave out) stays
QString searchText(const QString &text);
QString speedText(quint32 bytesPerSec);                // "850 KB/s"
QString ipText(quint32 ip);

} // namespace mx::slsk
