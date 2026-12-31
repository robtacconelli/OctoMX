// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX web module: data-driven provider definitions (private). Schema: src/net/web/README.md.
#pragma once

#include <QtCore/QHash>
#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QMap>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QUrl>

#include "mx/net_policy.h"
#include "mx/types.h"

namespace mx::web {

// How one output field is obtained from an item.
struct FieldSpec {
    QString path;        // value path inside the item ("a.b.0.c", "../title", "enclosure@url")
    QString tmpl;        // or a template "{path} [{other|urlencode}]"
    QString constant;    // or a constant value
    QRegularExpression regex;  // optional: applied to the text; group "v" or 1 (else whole match)
    QString transform;   // text | int | size | hash | magnet | date | unixtime | html | lower | bool
    QString format;      // date format for transform "date"
    bool valid() const { return !path.isEmpty() || !tmpl.isEmpty() || !constant.isEmpty(); }
};

struct FilesSpec {
    QString items;       // item-relative items path ("details.result[]", "files[]")
    FieldSpec path, size, url;
    QString filterField; // keep only entries whose filterField matches filterRegex
    QRegularExpression filterRegex;
    QRegularExpression exclude;   // drop entries whose path matches
    int maxFiles = 2000;
    bool valid() const { return !items.isEmpty() && path.valid(); }
};

struct DetailsSpec {     // optional second request per item (e.g. Internet Archive file lists)
    QString url;         // template over the item
    QString key = QStringLiteral("details");  // the parsed JSON is stored in the item under this key
    int maxItems = 8;    // only for the first N items of a page
    int timeoutMs = 8000;
    int minIntervalMs = -1;   // [maps-618] between the starts of details requests; -1: limits.minIntervalMs
    bool valid() const { return !url.isEmpty(); }
};

struct ProviderDef {
    QString id;
    QString name;
    QString homepage;
    QString notes;
    bool    enabled = true;
    QString origin;          // "builtin" or the file path it came from (last one that touched it)
    bool    userDefined = false;   // defined (not only overridden) by a user file
    // [localidx-618] the definition as it is: SHA-256 (hex) of the merged object (compact JSON, keys in order), set by
    // loadProviderFiles(). The answer to the question about an index of this computer or its network is for this
    // content only (needsLocalAnswer())
    QString fingerprint;

    // request
    QString url;             // template: {query} {page} {offset} {category} {pageSize} {adult_hide}
    QString method = QStringLiteral("GET");
    QString body;            // POST body template; {query_json} = JSON string literal of the query
    QString contentType;
    QMap<QString, QString> headers;
    QString spaceAs = QStringLiteral("%20");   // how spaces in {query} are encoded ("+", "%20", "-")
    QHash<int, QString> categories;           // MediaType → value for {category}
    bool    hasAnyCategory = false;           // categories contains "any"
    bool    strictCategories = false;         // types not in `categories` → provider not asked
    QString probeQuery = QStringLiteral("ubuntu");

    // paging / limits
    int firstPage = 1;
    int maxPages = 1;
    int pageSize = 0;        // results per page (to know whether a next page may exist); 0 = unknown
    int minIntervalMs = 1000;
    int timeoutMs = 10000;
    // [maps-618] the interval before a details request (details.minIntervalMs, else minIntervalMs)
    int detailsIntervalMs() const { return details.minIntervalMs >= 0 ? details.minIntervalMs : minIntervalMs; }
    int maxBytes = 4 * 1024 * 1024;

    // response
    QString format = QStringLiteral("json");  // json | rss | xml | regex
    QString items;           // json: path with [] ; rss/xml: element name ("item"); regex: pattern
    bool    decimalUnits = false;
    // [iss-2] json only: paths in the whole document to the number of matches the index has for the
    // query ("pagination.total") and to "a next page exists" ("pagination.hasNext"); either tells
    // whether to fetch the next page and whether the list was cut
    QString totalPath;
    QString hasNextPath;
    QHash<QString, FieldSpec> fields;   // name infoHash size seeders leechers numFiles published category
                                        // magnet torrentUrl httpUrl detailsUrl
    FilesSpec files;
    DetailsSpec details;

    // classification
    QList<QPair<QRegularExpression, MediaType>> categoryTypes;  // matched against `category`
    QList<QRegularExpression> adultCategories;
    MediaType defaultType = MediaType::Any;
    QStringList trackers;    // trackers of this index, added to magnets built for its rows ([maps-618] of its side only)
    // [maps-618] the side of request.url's host (mx::netpolicy::hostClassOf()): LOCAL (this computer or its network) or
    // OUTSIDE (the internet). Every request, redirect and result link of the index is held to it (sendWebRequest(),
    // resultLink())
    mx::netpolicy::HostClass side = mx::netpolicy::HostClass::Outside;
    bool matchName = true;   // drop rows whose name does not contain every query word
};

// [localidx-618] An index the user is asked about once before it is used: every request of it goes to this computer or
// its network (side Local: request.url and details.url, and its redirects, are held to it) and a file of the user
// defines it or changed it (a built-in index as the program has it is of the internet). A stranger's definition could
// make OctoMX call the router or another device at home at every search
bool needsLocalAnswer(const ProviderDef &d);

QString mediaTypeKey(MediaType t);                 // "any", "audio", "video", ...
MediaType mediaTypeFromKey(const QString &key);    // unknown → Any

// Parse one provider object (already merged). Returns false + *error if unusable. [maps-618] Every link of a definition
// (request.url, details.url, homepage) must be http(s), case ignored, after trimming (isWebUrlTemplate()); the name is
// cleaned by mapText() (a direction mark or a line break is taken out, never a reason to refuse the definition).
// [maps-618] One side only: the host of request.url and of details.url is written out (a {...} anywhere between "://"
// and the first "/", "?" or "#" is refused: a definition never needs it, and a host taken from a response could be
// anywhere) and both are of one class (mx::netpolicy::HostClass), the side of the index. homepage is not held to it:
// OctoMX never asks it, only the user opens it in the browser. Trackers of an index of the internet that are on this
// computer or its network are dropped
bool parseProviderDef(const QJsonObject &o, ProviderDef *out, QString *error);

// [maps-618] The links an index may use. A definition comes from outside (a download) and Qt's network access reads
// file:, qrc: and data: links as well: a request, a redirect and a link of a result are http or https, nothing else.
// isWebUrlTemplate(): a template of a definition, before expansion: it starts with "http://" or "https://" after
// trimming, case ignored. isWebUrl(): a link as it is sent, after expansion: scheme http or https, with a host.
// webLink(): a link of a result (torrentUrl, httpUrl, detailsUrl, a file's url, magnet): the trimmed link when it is
// http(s) with a host or a magnet: link, else empty
bool isWebUrlTemplate(const QString &tmpl);
bool isWebUrl(const QUrl &url);
QString webLink(const QString &link);
// [maps-618] The scheme and authority of a link template ("https://host:port"), as QUrl reads it; invalid when a {...}
// is in the authority (*templated) or there is no "://"
QUrl templateOrigin(const QString &tmpl, bool *templated = nullptr);
// [maps-618] A link of a result of an index on `side`: webLink(); and from an index of the internet nothing that leads
// to this computer or its network: such an http(s) link is dropped as a file: link is (a click would fetch from there:
// a download into the shared folder and shared, the page of a local service), and such trackers (tr), web seeds (ws),
// sources (xs, as), peers (x.pe) and nodes (dht) are taken out of a magnet link, the rest of it kept; each of these is
// read twice, as QUrl reads it and as libtorrent 2.1.3 does (its own parser, provider_def.cpp), and stays only when both
// give a host and both hosts are of the internet: one that either cannot read is dropped too (libtorrent
// announces to an http tracker with a GET and a query: to the router, to any path; on this computer only to a path
// that starts with /announce, its ssrf_mitigation). An index of this computer or its network may link to the internet:
// a local indexer (a relay to public indexes on the user's own machine, the real use) returns public magnet and
// .torrent links by its nature, and the user installed it on purpose and clicks. Its requests are held to one side
// all the same (sendWebRequest()): those go without a click
QString resultLink(const QString &link, mx::netpolicy::HostClass side);
// [maps-618] a tracker of an index on `side` (a definition's own "trackers", a "tr" of a magnet link): kept only when it is
// http, https or udp, both QUrl and libtorrent's reading of it (aux::parse_url_components) give a host, and both hosts
// are on `side`. A place that either cannot read is dropped, not taken for the internet
bool trackerOnSide(const QString &tracker, mx::netpolicy::HostClass side);

// [maps-618] What a definition file holds, from its bytes as they are. onlyDefinitions: the document is one definition
// object, an array whose every element is a definition object, or {"providers":[definition objects]} with no other key
// beside "providers"; a definition object is one with an id. Unknown keys INSIDE a definition object belong to that
// definition (the reader merges them into it, a later version may read them): they go with it. Anything else (a key
// beside "providers", a note or a number in the array, an object without an id) is the user's and is not lost by
// Remove or by an update. ids: each definition's id as the reader trims it, in the order of the file (a repeated id
// twice). readable: JSON within the bounds (kMaxProviderFileBytes, kMaxProviderObjects)
struct DefinitionFile {
    bool readable = false;
    bool onlyDefinitions = false;
    QStringList ids;
};
DefinitionFile readDefinitionFile(const QByteArray &bytes);

// [maps-3] what a definition file may hold (it may come from a download: outside data). A file over a bound is refused
// as a whole, with a plain message
inline constexpr qint64 kMaxProviderFileBytes = 1024 * 1024;   // installed or read
inline constexpr int kMaxProviderObjects = 200;                // definitions in one file
inline constexpr int kMaxProviderIdLength = 64;
inline constexpr int kMaxProviderNameLength = 128;
// [maps-3] An id is the base of a file name (made safe: installProviderFile()), a key inside the settings value
// web/providerEnabled, a node of the map and a value of the log (marked with userText()). Users have ids of their own in
// any script ("Mój indeks", "1337x+"): an update must not drop them, so every letter, digit, mark, punctuation and symbol
// is allowed, and inner spaces. Refused, with a plain message: empty, longer than kMaxProviderIdLength, a space at either
// end (the reader trims), a control or format character (ESC, line breaks, direction marks, zero-width characters), a
// line or paragraph separator, an unassigned, private-use or lone surrogate code point, "/" and "\". The settings do
// not nest by them (web/providerEnabled is one map, the id a key inside it) and the file name never has them; they are
// refused because an id names one index and reads as a path wherever it is shown with one
bool providerIdIsPlain(const QString &id);

// Provider objects in a document: {"providers":[...]}, a bare array, or a single object. More than kMaxProviderObjects:
// none, and *error says so.
QList<QJsonObject> providerObjects(const QByteArray &json, QString *error);

// Loads the built-in definitions (Qt resource :/mx/web/providers.json) and then each override file
// in order (missing files are ignored). An override object with the id of an existing provider is
// merged into it key by key (nested objects merged recursively), so {"id":"apibay","enabled":false}
// just disables it. Unknown ids add providers. Malformed providers are skipped with a message.
struct ProviderSet {
    QList<ProviderDef> providers;
    QStringList messages;    // warnings for the log
    QSet<QString> builtinIds;          // [maps-618] the ids of the built-in definitions
    QHash<QString, QString> refused;   // [maps-618] id -> why its (merged) definition was skipped (MX_TR)
};
// [maps-618] a file the definitions are read from, read once (the install checks what it would read)
struct ProviderFile {
    QString path;
    QByteArray bytes;
    bool readable = false;   // false: larger than kMaxProviderFileBytes or not readable (the reader says so)
};
QList<ProviderFile> readProviderFiles(const QStringList &paths);   // a missing file is left out
// `profile` selects the default-enabled set from the built-in "defaults" object (see
// providers.json); empty = the build's MX_WEB_DEFAULT_PROFILE ("standard" unless configured).
ProviderSet loadProviders(const QStringList &overrideFiles, const QByteArray &builtinOverride = QByteArray(),
                          const QString &profile = QString());
ProviderSet loadProviderFiles(const QList<ProviderFile> &files, const QByteArray &builtinOverride = QByteArray(),
                              const QString &profile = QString());
// [maps-618] the ids of the built-in definitions (builtinOverride, else the compiled-in list)
QSet<QString> builtinProviderIds(const QByteArray &builtinOverride = QByteArray());
QString defaultProviderProfile();

QJsonObject mergeJsonObjects(const QJsonObject &base, const QJsonObject &over);

} // namespace mx::web
