// SPDX-License-Identifier: GPL-3.0-or-later
#include "provider_def.h"
#include "mx/map_limits.h"
#include "mx/ui_text.h"

#include <algorithm>
#include <initializer_list>

#include <QtNetwork/QHostAddress>

#include <QtCore/QCryptographicHash>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QSet>

namespace mx::web {

static const char *const kTypeKeys[] = {"any", "audio", "video", "image", "document", "software", "archive", "other"};

QString mediaTypeKey(MediaType t)
{
    const int i = int(t);
    if (i < 0 || i > int(MediaType::Other)) return QStringLiteral("any");
    return QLatin1String(kTypeKeys[i]);
}

MediaType mediaTypeFromKey(const QString &key)
{
    const QString k = key.trimmed().toLower();
    for (int i = 0; i <= int(MediaType::Other); ++i)
        if (k == QLatin1String(kTypeKeys[i])) return MediaType(i);
    if (k == QLatin1String("movie") || k == QLatin1String("movies") || k == QLatin1String("tv")) return MediaType::Video;
    if (k == QLatin1String("music")) return MediaType::Audio;
    if (k == QLatin1String("book") || k == QLatin1String("books") || k == QLatin1String("text")) return MediaType::Document;
    if (k == QLatin1String("app") || k == QLatin1String("apps") || k == QLatin1String("games")) return MediaType::Software;
    return MediaType::Any;
}

static bool compileRegex(const QString &pattern, QRegularExpression *out, QString *error, const QString &what,
                         bool dotAll = false)
{
    QRegularExpression::PatternOptions opts = QRegularExpression::CaseInsensitiveOption;
    if (dotAll) opts |= QRegularExpression::DotMatchesEverythingOption;
    QRegularExpression re(pattern, opts);
    if (!re.isValid()) {
        if (error) *error = MX_TR("bad regex in %1: %2").arg(outsideText(what), re.errorString());
        return false;
    }
    *out = re;
    return true;
}

static bool parseField(const QJsonValue &v, FieldSpec *f, QString *error, const QString &what)
{
    if (v.isString()) {
        f->path = v.toString();
        return true;
    }
    if (!v.isObject()) {
        if (error) *error = MX_TR("field %1 must be a string or an object").arg(outsideText(what));
        return false;
    }
    const QJsonObject o = v.toObject();
    f->path = o.value(QLatin1String("path")).toString();
    f->tmpl = o.value(QLatin1String("template")).toString();
    const QJsonValue c = o.value(QLatin1String("value"));
    if (c.isString()) f->constant = c.toString();
    else if (c.isDouble()) f->constant = QString::number(c.toDouble(), 'g', 17);
    else if (c.isBool()) f->constant = c.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    f->transform = o.value(QLatin1String("transform")).toString().toLower();
    f->format = o.value(QLatin1String("format")).toString();
    const QString rx = o.value(QLatin1String("regex")).toString();
    if (!rx.isEmpty() && !compileRegex(rx, &f->regex, error, what, true)) return false;
    if (!f->valid()) {
        if (error) *error = MX_TR("field %1 has no path/template/value").arg(outsideText(what));
        return false;
    }
    return true;
}

bool providerIdIsPlain(const QString &id)
{
    if (id.isEmpty() || id.size() > kMaxProviderIdLength || id != id.trimmed()) return false;
    for (qsizetype i = 0; i < id.size(); ++i) {
        char32_t u = id.at(i).unicode();
        if (QChar::isHighSurrogate(u) && i + 1 < id.size() && QChar::isLowSurrogate(id.at(i + 1).unicode()))
            u = QChar::surrogateToUcs4(char16_t(u), id.at(++i).unicode());
        else if (QChar::isSurrogate(u))
            return false;                      // half of a pair
        if (u == U'/' || u == U'\\') return false;
        switch (QChar::category(u)) {
        case QChar::Other_Control:             // ESC, line breaks
        case QChar::Other_Format:              // direction marks (U+202E ...), zero-width characters
        case QChar::Separator_Line:
        case QChar::Separator_Paragraph:
        case QChar::Other_NotAssigned:
        case QChar::Other_PrivateUse:
        case QChar::Other_Surrogate:
            return false;
        default:
            break;
        }
    }
    return true;
}

bool isWebUrlTemplate(const QString &tmpl)
{
    const QString t = tmpl.trimmed();
    return t.startsWith(QLatin1String("http://"), Qt::CaseInsensitive) || t.startsWith(QLatin1String("https://"), Qt::CaseInsensitive);
}

bool isWebUrl(const QUrl &url)
{
    const QString scheme = url.scheme();
    return url.isValid() && !url.host().isEmpty()
           && (scheme.compare(QLatin1String("http"), Qt::CaseInsensitive) == 0 || scheme.compare(QLatin1String("https"), Qt::CaseInsensitive) == 0);
}

QString webLink(const QString &link)
{
    const QString s = link.trimmed();
    if (s.startsWith(QLatin1String("magnet:"), Qt::CaseInsensitive)) return s;
    return isWebUrl(QUrl(s, QUrl::TolerantMode)) ? s : QString();
}

QUrl templateOrigin(const QString &tmpl, bool *templated)
{
    if (templated) *templated = false;
    const QString t = tmpl.trimmed();
    const qsizetype start = t.indexOf(QLatin1String("://"));
    if (start < 0) return QUrl();
    qsizetype end = start + 3;
    while (end < t.size() && t.at(end) != QLatin1Char('/') && t.at(end) != QLatin1Char('?') && t.at(end) != QLatin1Char('#'))
        ++end;
    const QString authority = t.mid(start + 3, end - start - 3);   // as QUrl cuts it ("\" stays in it)
    if (authority.contains(QLatin1Char('{')) || authority.contains(QLatin1Char('}'))) {
        if (templated) *templated = true;
        return QUrl();
    }
    return QUrl(t.left(end), QUrl::TolerantMode);
}

namespace {
using mx::netpolicy::HostClass;

bool leadsHome(const QUrl &u)
{
    return !u.host().isEmpty() && mx::netpolicy::hostClassOf(u) == HostClass::Local;
}

// [maps-618] What libtorrent 2.1.3 makes of a place of a magnet link (third_party/src/libtorrent-rasterbar-2.1.3:
// magnet_uri.cpp, escape_string.cpp, parse_url.cpp, socket_io.cpp), written again here so that what it would connect
// to is classed, not only what QUrl reads. A place is kept only when both readings have a host on the index's side.
struct LtPlace {
    bool ok = false;   // libtorrent reads a host (and a port, when one is written) from it
    QByteArray host;   // as libtorrent hands it to its resolver: brackets stripped, nothing else changed
    int port = -1;
};

bool ltSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

// unescape_string(): "+" is a space; "%" takes two hex digits, else the whole value is dropped
bool ltUnescape(const QByteArray &in, QByteArray *out)
{
    out->clear();
    auto hex = [](char c) { return (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1; };
    for (qsizetype i = 0; i < in.size(); ++i) {
        const char c = in.at(i);
        if (c == '+') { out->append(' '); continue; }
        if (c != '%') { out->append(c); continue; }
        if (i + 2 >= in.size()) return false;
        const int hi = hex(in.at(i + 1)), lo = hex(in.at(i + 2));
        if (hi < 0 || lo < 0) return false;
        out->append(char(hi * 16 + lo));
        i += 2;
    }
    return true;
}

// LDH as parse_url.cpp checks a host name: letters, digits, "-" and "."; in brackets also ":", "%", "_" and "~"
bool ltHostChars(const QByteArray &h, bool bracketed)
{
    for (char c : h) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.') continue;
        if (bracketed && (c == ':' || c == '%' || c == '_' || c == '~')) continue;
        return false;
    }
    return true;
}

bool ltDecimal(const QByteArray &digits, int *value)
{
    if (digits.isEmpty() || digits.size() > 9) return false;   // std::from_chars into an int: no sign here, and no overflow
    int v = 0;
    for (char c : digits) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    *value = v;
    return true;
}

// aux::parse_url_components(): a tracker or a web seed. Leading white space is skipped, the scheme ends at the first
// ":" of the whole text and "://" must follow; "user:pass@" is cut only when a ":" comes before an "@" that comes before
// the first "/", "?" or "#"; a host in brackets loses them (whatever it is); a port is decimal digits only
LtPlace ltUrlPlace(const QByteArray &url)
{
    LtPlace p;
    qsizetype start = 0;
    while (start < url.size() && ltSpace(url.at(start))) ++start;
    const qsizetype colon0 = url.indexOf(':');
    if (colon0 < 0 || url.mid(colon0, 3) != "://") return p;
    start = colon0 + 3;
    auto findFrom = [&url](char c, qsizetype from) { const qsizetype i = url.indexOf(c, from); return i < 0 ? url.size() : i; };
    const qsizetype at = findFrom('@', start);
    const qsizetype colon = findFrom(':', start);
    const qsizetype end = std::min({findFrom('/', start), findFrom('?', start), findFrom('#', start)});
    if (at != url.size() && colon != url.size() && colon < at && at < end) start = at + 1;
    qsizetype portPos;
    bool bracketed = false;
    if (start < url.size() && url.at(start) == '[') {
        const qsizetype close = url.indexOf(']', start);
        if (close < 0) return p;
        p.host = url.mid(start + 1, close - start - 1);
        portPos = findFrom(':', close);
        bracketed = true;
    } else {
        portPos = findFrom(':', start);
        p.host = portPos < end ? url.mid(start, portPos - start) : url.mid(start, end - start);
    }
    if (p.host.isEmpty() || !ltHostChars(p.host, bracketed)) return p;
    if (portPos < end && !ltDecimal(url.mid(portPos + 1, end - portPos - 1), &p.port)) return p;
    p.ok = true;
    return p;
}

// aux::parse_endpoint() (x.pe): an address and a port, never a name; the value is not unescaped
LtPlace ltPeerPlace(const QByteArray &raw)
{
    LtPlace p;
    QByteArray str = raw.trimmed();
    QByteArray addr, port;
    if (str.startsWith('[')) {
        const qsizetype close = str.indexOf(']');
        if (close < 0 || str.mid(close + 1, 1) != ":") return p;
        addr = str.mid(1, close - 1);
        port = str.mid(close + 2);
    } else {
        const qsizetype colon = str.indexOf(':');
        if (colon < 0) return p;
        addr = str.left(colon);
        port = str.mid(colon + 1);
    }
    QHostAddress a;
    if (!a.setAddress(QString::fromLatin1(addr)) || !ltDecimal(port, &p.port)) return p;
    p.host = addr;
    p.ok = true;
    return p;
}

// "dht": the host before the last ":" (a name too), a port of 1 to 65534; the value is not unescaped
LtPlace ltDhtPlace(const QByteArray &raw)
{
    LtPlace p;
    const qsizetype colon = raw.lastIndexOf(':');
    if (colon <= 0 || !ltDecimal(raw.mid(colon + 1), &p.port) || p.port <= 0 || p.port >= 65535) return p;
    p.host = raw.left(colon);
    p.ok = true;
    return p;
}

bool ltOnSide(const LtPlace &p, HostClass side)
{
    return p.ok && mx::netpolicy::hostClass(QString::fromLatin1(p.host), p.port) == side;
}

// QUrl's reading: valid, one of `schemes`, a host, on `side`
bool qurlOnSide(const QUrl &u, std::initializer_list<const char *> schemes, HostClass side)
{
    if (!u.isValid() || u.host().isEmpty()) return false;
    bool known = false;
    for (const char *s : schemes) known = known || u.scheme().compare(QLatin1String(s), Qt::CaseInsensitive) == 0;
    return known && mx::netpolicy::hostClassOf(u) == side;
}

// a tracker ("tr", also the definition's own "trackers"), a web seed ("ws"), a source of the .torrent ("xs", "as"):
// unescaped once as libtorrent does it (unless `escaped` is false: a definition's tracker is written as it is meant)
bool urlPlaceOnSide(const QByteArray &value, bool escaped, bool tracker, HostClass side)
{
    QByteArray text = value;
    if (escaped && !ltUnescape(value, &text)) return false;
    if (tracker) {   // aux::is_valid_tracker_url(): no control character, no space
        for (char c : text) if (uchar(c) <= 0x20 || uchar(c) == 0x7f) return false;
    }
    const LtPlace lt = ltUrlPlace(text);
    const QUrl u(QString::fromUtf8(text).trimmed(), QUrl::TolerantMode);
    return ltOnSide(lt, side)
           && (tracker ? qurlOnSide(u, {"http", "https", "udp"}, side) : qurlOnSide(u, {"http", "https"}, side));
}

QString magnetWithoutLocalPlaces(const QString &magnet, HostClass side)
{
    const qsizetype q = magnet.indexOf(QLatin1Char('?'));
    if (q < 0) return magnet;
    QStringList kept;
    const QStringList parts = magnet.mid(q + 1).split(QLatin1Char('&'));
    for (const QString &part : parts) {
        const qsizetype eq = part.indexOf(QLatin1Char('='));
        const QString key = (eq < 0 ? part : part.left(eq)).toLower();
        const QByteArray raw = eq < 0 ? QByteArray() : part.mid(eq + 1).toUtf8();
        const QString base = key.section(QLatin1Char('.'), 0, 0);   // "tr.1" is a tracker too
        bool keep = true;
        if (key == QLatin1String("x.pe")) {   // host:port, addresses only
            const QString value = QUrl::fromPercentEncoding(raw).trimmed();
            keep = ltOnSide(ltPeerPlace(raw), side) && qurlOnSide(QUrl(QStringLiteral("x://") + value, QUrl::StrictMode), {"x"}, side);
        } else if (base == QLatin1String("dht")) {   // host:port, a name too
            const QString value = QUrl::fromPercentEncoding(raw).trimmed();
            keep = ltOnSide(ltDhtPlace(raw), side) && qurlOnSide(QUrl(QStringLiteral("x://") + value, QUrl::StrictMode), {"x"}, side);
        } else if (base == QLatin1String("tr") || base == QLatin1String("ws") || base == QLatin1String("xs") || base == QLatin1String("as")) {
            keep = urlPlaceOnSide(raw, true, base == QLatin1String("tr"), side);
        }
        if (keep) kept << part;
    }
    return magnet.left(q + 1) + kept.join(QLatin1Char('&'));
}
} // namespace

bool trackerOnSide(const QString &tracker, HostClass side)
{
    return urlPlaceOnSide(tracker.trimmed().toUtf8(), false, true, side);
}

QString resultLink(const QString &link, mx::netpolicy::HostClass side)
{
    const QString s = webLink(link);
    if (s.isEmpty() || side == mx::netpolicy::HostClass::Local) return s;
    if (s.startsWith(QLatin1String("magnet:"), Qt::CaseInsensitive)) return magnetWithoutLocalPlaces(s, side);
    return leadsHome(QUrl(s, QUrl::TolerantMode)) ? QString() : s;
}

DefinitionFile readDefinitionFile(const QByteArray &bytes)
{
    DefinitionFile f;
    if (bytes.size() > kMaxProviderFileBytes) return f;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes);
    if (doc.isNull()) return f;
    QJsonArray arr;
    bool only = true;
    if (doc.isArray()) {
        arr = doc.array();
    } else if (doc.object().contains(QLatin1String("providers"))) {
        const QJsonObject top = doc.object();
        only = top.size() == 1 && top.value(QLatin1String("providers")).isArray();   // nothing beside "providers"
        arr = top.value(QLatin1String("providers")).toArray();
    } else {
        arr.append(doc.object());
    }
    if (arr.size() > kMaxProviderObjects) return f;
    for (const QJsonValue &v : std::as_const(arr)) {
        const QString id = v.toObject().value(QLatin1String("id")).toString().trimmed();
        if (!v.isObject() || id.isEmpty()) { only = false; continue; }   // the reader skips it: it is the user's all the same
        f.ids << id;
    }
    f.readable = !f.ids.isEmpty();
    f.onlyDefinitions = f.readable && only;
    return f;
}

bool parseProviderDef(const QJsonObject &o, ProviderDef *out, QString *error)
{
    ProviderDef d;
    d.id = o.value(QLatin1String("id")).toString().trimmed();
    if (d.id.isEmpty()) { if (error) *error = MX_TR("provider without id"); return false; }
    if (d.id.size() > kMaxProviderIdLength) {   // [maps-3]
        if (error) *error = MX_TR("provider id longer than %1 characters").arg(QString::number(kMaxProviderIdLength));
        return false;
    }
    if (!providerIdIsPlain(d.id)) {   // [maps-3]
        if (error) *error = MX_TR("%1: a provider id has no control or invisible characters, no unassigned ones, no \"/\" and no \"\\\"").arg(outsideText(d.id));
        return false;
    }
    d.name = o.value(QLatin1String("name")).toString(d.id);
    if (d.name.size() > kMaxProviderNameLength) {   // [maps-3]
        if (error) *error = MX_TR("%1: name longer than %2 characters").arg(outsideText(d.id), QString::number(kMaxProviderNameLength));
        return false;
    }
    // [maps-618] the name is shown (the list, the question before Remove, the map, the log): the rule of every text from
    // outside on the screen, mapText(); nothing of it is a reason to refuse the definition
    d.name = mapText(d.name);
    if (d.name.isEmpty()) d.name = d.id;
    d.homepage = o.value(QLatin1String("homepage")).toString().trimmed();
    if (!d.homepage.isEmpty() && !isWebUrlTemplate(d.homepage)) {   // [maps-618] it is opened in the browser
        if (error) *error = MX_TR("%1: homepage must be http(s)").arg(outsideText(d.id));
        return false;
    }
    d.notes = o.value(QLatin1String("notes")).toString();
    d.enabled = o.value(QLatin1String("enabled")).toBool(true);

    const QJsonObject rq = o.value(QLatin1String("request")).toObject();
    d.url = rq.value(QLatin1String("url")).toString().trimmed();
    bool templated = false;
    const QUrl origin = templateOrigin(d.url, &templated);
    if (!isWebUrlTemplate(d.url) || (!templated && origin.host().isEmpty())) {   // [maps-618] case ignored, after trimming
        if (error) *error = MX_TR("%1: request.url must be http(s)").arg(outsideText(d.id));
        return false;
    }
    if (templated) {   // [maps-618] one side only: the host is known before anything is sent
        if (error) *error = MX_TR("%1: the host of %2 cannot be a template").arg(outsideText(d.id), QStringLiteral("request.url"));
        return false;
    }
    d.side = mx::netpolicy::hostClassOf(origin);
    d.method = rq.value(QLatin1String("method")).toString(QStringLiteral("GET")).toUpper();
    if (d.method != QLatin1String("GET") && d.method != QLatin1String("POST")) {
        if (error) *error = MX_TR("%1: method must be GET or POST").arg(outsideText(d.id));
        return false;
    }
    d.body = rq.value(QLatin1String("body")).toString();
    d.contentType = rq.value(QLatin1String("contentType")).toString();
    const QJsonObject hdr = rq.value(QLatin1String("headers")).toObject();
    for (auto it = hdr.begin(); it != hdr.end(); ++it) d.headers.insert(it.key(), it.value().toString());
    d.spaceAs = rq.value(QLatin1String("spaceAs")).toString(QStringLiteral("%20"));
    const QJsonObject cats = rq.value(QLatin1String("categories")).toObject();
    for (auto it = cats.begin(); it != cats.end(); ++it) {
        const QString k = it.key().toLower();
        if (k == QLatin1String("any")) d.hasAnyCategory = true;
        const MediaType t = mediaTypeFromKey(k);
        if (t == MediaType::Any && k != QLatin1String("any")) continue;
        d.categories.insert(int(t), it.value().isDouble() ? QString::number(it.value().toInteger()) : it.value().toString());
    }
    d.strictCategories = rq.value(QLatin1String("strictCategories")).toBool(false);
    d.probeQuery = rq.value(QLatin1String("probeQuery")).toString(d.probeQuery);

    const QJsonObject pg = o.value(QLatin1String("paging")).toObject();
    d.firstPage = pg.value(QLatin1String("first")).toInt(1);
    d.maxPages = qBound(1, pg.value(QLatin1String("maxPages")).toInt(1), 20);
    d.pageSize = qMax(0, pg.value(QLatin1String("pageSize")).toInt(0));

    const QJsonObject lim = o.value(QLatin1String("limits")).toObject();
    d.minIntervalMs = qBound(0, lim.value(QLatin1String("minIntervalMs")).toInt(1000), 60000);
    d.timeoutMs = qBound(1000, lim.value(QLatin1String("timeoutMs")).toInt(10000), 60000);
    d.maxBytes = qBound(1024, lim.value(QLatin1String("maxBytes")).toInt(4 * 1024 * 1024), 4 * 1024 * 1024);

    const QJsonObject rs = o.value(QLatin1String("response")).toObject();
    d.format = rs.value(QLatin1String("format")).toString(QStringLiteral("json")).toLower();
    if (d.format == QLatin1String("html")) d.format = QStringLiteral("regex");
    if (d.format != QLatin1String("json") && d.format != QLatin1String("rss") && d.format != QLatin1String("xml")
        && d.format != QLatin1String("regex")) {
        if (error) *error = MX_TR("%1: unknown response.format %2").arg(outsideText(d.id), outsideText(d.format));
        return false;
    }
    d.items = rs.value(QLatin1String("items")).toString();
    if (d.items.isEmpty()) {
        if (d.format == QLatin1String("rss") || d.format == QLatin1String("xml")) d.items = QStringLiteral("item");
        else if (d.format == QLatin1String("json")) d.items = QStringLiteral("[]");
        else { if (error) *error = MX_TR("%1: regex format needs response.items").arg(outsideText(d.id)); return false; }
    }
    if (d.format == QLatin1String("regex")) {
        QRegularExpression probe;
        if (!compileRegex(d.items, &probe, error, d.id + QStringLiteral(".items"), true)) return false;
    }
    d.decimalUnits = rs.value(QLatin1String("decimalUnits")).toBool(false);
    d.totalPath = rs.value(QLatin1String("total")).toString();       // [iss-2]
    d.hasNextPath = rs.value(QLatin1String("hasNext")).toString();
    const QJsonObject fields = rs.value(QLatin1String("fields")).toObject();
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        FieldSpec f;
        if (!parseField(it.value(), &f, error, d.id + QLatin1Char('.') + it.key())) return false;
        d.fields.insert(it.key(), f);
    }
    if (!d.fields.contains(QLatin1String("name"))) {
        if (error) *error = MX_TR("%1: response.fields.name is required").arg(outsideText(d.id));
        return false;
    }
    if (!d.fields.contains(QLatin1String("infoHash")) && !d.fields.contains(QLatin1String("magnet"))
        && !d.fields.contains(QLatin1String("httpUrl"))) {
        if (error) *error = MX_TR("%1: needs fields.infoHash, fields.magnet or fields.httpUrl").arg(outsideText(d.id));
        return false;
    }
    const QJsonObject fl = rs.value(QLatin1String("files")).toObject();
    if (!fl.isEmpty()) {
        d.files.items = fl.value(QLatin1String("items")).toString();
        if (!parseField(fl.value(QLatin1String("path")), &d.files.path, error, d.id + QStringLiteral(".files.path"))) return false;
        if (fl.contains(QLatin1String("size")) && !parseField(fl.value(QLatin1String("size")), &d.files.size, error, d.id + QStringLiteral(".files.size"))) return false;
        if (fl.contains(QLatin1String("url")) && !parseField(fl.value(QLatin1String("url")), &d.files.url, error, d.id + QStringLiteral(".files.url"))) return false;
        const QJsonObject flt = fl.value(QLatin1String("filter")).toObject();
        d.files.filterField = flt.value(QLatin1String("field")).toString();
        if (!d.files.filterField.isEmpty()
            && !compileRegex(flt.value(QLatin1String("regex")).toString(), &d.files.filterRegex, error, d.id + QStringLiteral(".files.filter")))
            return false;
        const QString ex = fl.value(QLatin1String("exclude")).toString();
        if (!ex.isEmpty() && !compileRegex(ex, &d.files.exclude, error, d.id + QStringLiteral(".files.exclude"))) return false;
        d.files.maxFiles = qBound(1, fl.value(QLatin1String("maxFiles")).toInt(2000), 20000);
    }
    const QJsonObject dt = o.value(QLatin1String("details")).toObject();
    if (!dt.isEmpty()) {
        d.details.url = dt.value(QLatin1String("url")).toString().trimmed();
        bool detailsTemplated = false;
        const QUrl detailsOrigin = templateOrigin(d.details.url, &detailsTemplated);
        if (!d.details.url.isEmpty() && (!isWebUrlTemplate(d.details.url) || (!detailsTemplated && detailsOrigin.host().isEmpty()))) {   // [maps-618] a request as request.url is
            if (error) *error = MX_TR("%1: details.url must be http(s)").arg(outsideText(d.id));
            return false;
        }
        if (!d.details.url.isEmpty() && detailsTemplated) {
            if (error) *error = MX_TR("%1: the host of %2 cannot be a template").arg(outsideText(d.id), QStringLiteral("details.url"));
            return false;
        }
        if (!d.details.url.isEmpty() && mx::netpolicy::hostClassOf(detailsOrigin) != d.side) {   // [maps-618] one side only
            if (error)
                *error = MX_TR("%1: an index cannot mix addresses of this computer or its network with addresses on the internet")
                             .arg(outsideText(d.id));
            return false;
        }
        d.details.key = dt.value(QLatin1String("key")).toString(QStringLiteral("details"));
        d.details.maxItems = qBound(0, dt.value(QLatin1String("maxItems")).toInt(8), 50);
        d.details.timeoutMs = qBound(1000, dt.value(QLatin1String("timeoutMs")).toInt(8000), 30000);
        // [maps-618] a pace of its own for the details requests (a site may serve them cheaper than a search page)
        d.details.minIntervalMs = dt.contains(QLatin1String("minIntervalMs"))
                                      ? qBound(0, dt.value(QLatin1String("minIntervalMs")).toInt(1000), 60000) : -1;
    }

    for (const QJsonValue &v : o.value(QLatin1String("categoryTypes")).toArray()) {
        const QJsonObject c = v.toObject();
        QRegularExpression re;
        if (!compileRegex(c.value(QLatin1String("match")).toString(), &re, error, d.id + QStringLiteral(".categoryTypes"))) return false;
        d.categoryTypes.append({re, mediaTypeFromKey(c.value(QLatin1String("type")).toString())});
    }
    for (const QJsonValue &v : o.value(QLatin1String("adultCategories")).toArray()) {
        QRegularExpression re;
        if (!compileRegex(v.toString(), &re, error, d.id + QStringLiteral(".adultCategories"))) return false;
        d.adultCategories.append(re);
    }
    d.defaultType = mediaTypeFromKey(o.value(QLatin1String("defaultType")).toString());
    d.matchName = o.value(QLatin1String("matchName")).toBool(true);
    for (const QJsonValue &v : o.value(QLatin1String("trackers")).toArray()) {
        const QString t = v.toString().trimmed();
        // [maps-618] an index of the internet announces nowhere on this computer or its network, read as libtorrent
        // reads the tracker too (trackerOnSide(); resultLink())
        if (!t.isEmpty() && (d.side == mx::netpolicy::HostClass::Local || trackerOnSide(t, d.side)))
            d.trackers << t;
    }
    *out = d;
    return true;
}

QList<QJsonObject> providerObjects(const QByteArray &json, QString *error)
{
    QList<QJsonObject> out;
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &pe);
    if (doc.isNull()) {
        if (error) *error = MX_TR("JSON error at offset %1: %2").arg(QString::number(pe.offset)).arg(pe.errorString());
        return out;
    }
    QJsonArray arr;
    if (doc.isArray()) arr = doc.array();
    else if (doc.object().contains(QLatin1String("providers"))) arr = doc.object().value(QLatin1String("providers")).toArray();
    else arr.append(doc.object());
    if (arr.size() > kMaxProviderObjects) {   // [maps-3]
        if (error) *error = MX_TR("more than %1 definitions in one file").arg(QString::number(kMaxProviderObjects));
        return out;
    }
    for (const QJsonValue &v : arr)
        if (v.isObject()) out << v.toObject();
    if (out.isEmpty() && error) *error = MX_TR("no provider objects");
    return out;
}

QJsonObject mergeJsonObjects(const QJsonObject &base, const QJsonObject &over)
{
    QJsonObject r = base;
    for (auto it = over.begin(); it != over.end(); ++it) {
        if (it.value().isObject() && r.value(it.key()).isObject())
            r.insert(it.key(), mergeJsonObjects(r.value(it.key()).toObject(), it.value().toObject()));
        else
            r.insert(it.key(), it.value());
    }
    return r;
}

QString defaultProviderProfile()
{
#ifdef MX_WEB_DEFAULT_PROFILE
    return QStringLiteral(MX_WEB_DEFAULT_PROFILE);
#else
    return QStringLiteral("standard");
#endif
}

static QByteArray builtinBytes(const QByteArray &builtinOverride, QStringList *messages)
{
    if (!builtinOverride.isEmpty()) return builtinOverride;
    QFile f(QStringLiteral(":/mx/web/providers.json"));
    if (f.open(QIODevice::ReadOnly)) return f.readAll();
    if (messages) *messages << QStringLiteral("built-in provider list missing");
    return QByteArray();
}

bool needsLocalAnswer(const ProviderDef &d)   // [localidx-618]
{
    return d.side == mx::netpolicy::HostClass::Local && (d.userDefined || d.origin != QLatin1String("builtin"));
}

QSet<QString> builtinProviderIds(const QByteArray &builtinOverride)
{
    QSet<QString> ids;
    for (const QJsonObject &o : providerObjects(builtinBytes(builtinOverride, nullptr), nullptr)) {
        const QString id = o.value(QLatin1String("id")).toString().trimmed();
        if (!id.isEmpty()) ids.insert(id);
    }
    return ids;
}

QList<ProviderFile> readProviderFiles(const QStringList &paths)
{
    QList<ProviderFile> out;
    for (const QString &path : paths) {
        QFile f(path);
        if (!f.exists()) continue;
        ProviderFile pf;
        pf.path = path;
        if (f.size() <= kMaxProviderFileBytes && f.open(QIODevice::ReadOnly)) {
            pf.bytes = f.read(kMaxProviderFileBytes + 1);
            pf.readable = pf.bytes.size() <= kMaxProviderFileBytes;
            if (!pf.readable) pf.bytes.clear();
        }
        out << pf;
    }
    return out;
}

ProviderSet loadProviders(const QStringList &overrideFiles, const QByteArray &builtinOverride, const QString &profile)
{
    return loadProviderFiles(readProviderFiles(overrideFiles), builtinOverride, profile);
}

ProviderSet loadProviderFiles(const QList<ProviderFile> &files, const QByteArray &builtinOverride, const QString &profile)
{
    ProviderSet set;
    QList<QString> order;
    QHash<QString, QJsonObject> objs;
    QHash<QString, QString> origin;
    QSet<QString> userDefined;

    auto ingest = [&](const QByteArray &data, const QString &src, bool user) {
        QString err;
        const QList<QJsonObject> list = providerObjects(data, &err);
        if (list.isEmpty()) { set.messages << QStringLiteral("%1: %2").arg(src, err); return; }
        for (const QJsonObject &o : list) {
            const QString id = o.value(QLatin1String("id")).toString().trimmed();
            if (id.isEmpty()) { set.messages << QStringLiteral("%1: provider without id skipped").arg(src); continue; }
            if (!user) set.builtinIds.insert(id);
            if (objs.contains(id)) {
                objs[id] = mergeJsonObjects(objs.value(id), o);
            } else {
                objs.insert(id, o);
                order << id;
                if (user) userDefined.insert(id);
            }
            origin[id] = src;
        }
    };

    const QByteArray builtin = builtinBytes(builtinOverride, &set.messages);
    if (!builtin.isEmpty()) ingest(builtin, QStringLiteral("builtin"), false);
    // Default-enabled set of the built-in providers ("defaults" in providers.json, profile picked
    // at build time with MX_WEB_DEFAULT_PROFILE). Applied before the user's override files, so
    // those (and the user's per-provider toggles) still win.
    const QJsonObject defaults = QJsonDocument::fromJson(builtin).object().value(QLatin1String("defaults")).toObject();
    if (!defaults.isEmpty()) {
        const QString prof = profile.isEmpty() ? defaultProviderProfile() : profile;
        const QJsonValue list = defaults.value(prof);
        if (!list.isArray()) {
            set.messages << QStringLiteral("builtin: unknown default profile \"%1\", all providers enabled").arg(prof);
        } else {
            QSet<QString> on;
            for (const QJsonValue &v : list.toArray()) on.insert(v.toString());
            if (!on.contains(QStringLiteral("*")))
                for (const QString &id : std::as_const(order))
                    if (!on.contains(id)) objs[id].insert(QStringLiteral("enabled"), false);
        }
    }
    for (const ProviderFile &f : files) {
        if (!f.readable) {
            set.messages << QStringLiteral("%1: cannot read (or larger than 1 MB)").arg(f.path);
            continue;
        }
        ingest(f.bytes, f.path, true);
    }
    for (const QString &id : order) {
        ProviderDef d;
        QString err;
        if (!parseProviderDef(objs.value(id), &d, &err)) {
            set.messages << QStringLiteral("%1: provider %2 skipped: %3").arg(origin.value(id), id, err);
            set.refused.insert(id, err);
            continue;
        }
        d.origin = origin.value(id);
        d.userDefined = userDefined.contains(id);
        // [localidx-618] QJsonObject keeps its keys in order: the same definition gives the same bytes
        d.fingerprint = QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(objs.value(id)).toJson(QJsonDocument::Compact),
                                                                     QCryptographicHash::Sha256).toHex());
        set.providers << d;
    }
    return set;
}

} // namespace mx::web
