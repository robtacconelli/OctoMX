// SPDX-License-Identifier: GPL-3.0-or-later
// [ed3k-12] the two ed3k links that are no downloads: a node (Protocol.md 13.2) and a source of node lists
// (ed3k bootstrap.md 3). Checked here so that the interface can tell the user before anything is kept.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>

namespace mx {

// ed3k:nodes?url=<percent-encoded HTTPS URL>&key=<signer key, base32>: false when url or key is missing or
// repeated, the key does not decode to 32 bytes, or the url is no absolute HTTPS URL with a host
bool parseEd3kNodesLink(const QString &link, QString *url = nullptr, QByteArray *key = nullptr);
QString formatEd3kNodesLink(const QString &url, const QByteArray &key);   // the key in base32, lower case, no padding
// ed3k:node?id=<32 hex>&ep=<IPv4:port>[&ep=<IPv6 endpoint>]: one id, one IPv4 endpoint (the family OctoMX uses)
bool isEd3kNodeLink(const QString &link);

} // namespace mx
