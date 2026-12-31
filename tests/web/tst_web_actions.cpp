// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] The two actions of the Web tab that change what OctoMX keeps of an index:
//   Remove deletes a definition file of the user, so one rule says which (WebSearchPlugin::removableFile()): a regular
//   file of this profile's providers.d, holding exactly that one definition, named by no other file, never a built-in
//   index nor a file that only changes one. The list offers Remove by that rule, and Remove asks it again at the moment
//   of deleting. Refused: nothing changes, and the server messages say why.
//   Try Now asks a failing index once and keeps what is known of it: it stays out of searches until an attempt
//   succeeds, a failed try doubles its wait (at most 6 h), and one index is never asked twice at the same time nor
//   sooner than its minimum interval after the last request.
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPointer>
#include <QtCore/QProcess>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <algorithm>
#include <functional>

#ifdef Q_OS_UNIX
#include <unistd.h>   // [maps-review] link()
#endif
#ifdef MX_TEST_TLS
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <QtNetwork/QSslError>
#include <QtNetwork/QSslSocket>
#include <memory>
#endif

#include "http_index_provider.h"
#include "response_parser.h"
#include "provider_def.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "web_search_plugin.h"

using namespace mx;
using namespace mx::web;

namespace {

// a definition the plugin can load; minIntervalMs < 0: the definition says none (the default, 1000 ms)
QByteArray definition(const QString &id, const QString &base = QStringLiteral("https://index.example"), int minIntervalMs = 0)
{
    QJsonObject o{{QStringLiteral("id"), id},
                  {QStringLiteral("name"), QStringLiteral("Index ") + id},
                  {QStringLiteral("request"), QJsonObject{{QStringLiteral("url"), base + QStringLiteral("/s?q={query}")}, {QStringLiteral("probeQuery"), QStringLiteral("test")}}},
                  {QStringLiteral("response"), QJsonObject{{QStringLiteral("format"), QStringLiteral("json")},
                                                           {QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QStringLiteral("name")}, {QStringLiteral("infoHash"), QStringLiteral("info_hash")}}}}}};
    if (minIntervalMs >= 0) o.insert(QStringLiteral("limits"), QJsonObject{{QStringLiteral("minIntervalMs"), minIntervalMs}});
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}
QByteArray list(const QList<QByteArray> &defs)
{
    QByteArray out = "[";
    for (qsizetype i = 0; i < defs.size(); ++i) out += (i ? "," : "") + defs.at(i);
    return out + "]";
}
bool write(const QString &path, const QByteArray &bytes)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}
QByteArray read(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("(missing)");
}
// every file under a folder, by its path inside it, with its bytes (links read through, and listed as links)
QMap<QString, QByteArray> snapshot(const QString &dir)
{
    QMap<QString, QByteArray> m;
    QDirIterator it(dir, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        const QFileInfo fi(p);
        const QString key = QDir(dir).relativeFilePath(p);
        if (fi.isSymLink()) m.insert(key, "link to " + fi.symLinkTarget().toUtf8());
        else if (fi.isDir()) m.insert(key + QLatin1Char('/'), QByteArray());
        else m.insert(key, read(p));
    }
    return m;
}

// an index without a network: the test says what it answers
class FakeIndex : public SearchBackend {
public:
    explicit FakeIndex(const QString &id) : m_id(id) {}
    QString id() const override { return m_id; }
    QString displayName() const override { return m_id.toUpper(); }
    QString description() const override { return m_id + QStringLiteral(".example"); }
    QString address() const override { return QStringLiteral("https://%1.example/").arg(m_id); }
    bool accepts(const BackendQuery &) const override { return true; }
    void search(const BackendQuery &) override { ++searches; }
    void cancel(quint32) override {}
    void cancelAll() override {}
    void probe() override { ++probes; }
    bool canProbe() const override { return true; }
    void answers(int latencyMs = 120) { markOk(latencyMs, 3); }
    void fails() { markFailed(MX_TT("HTTP %1, refused by the site").num(403), 80, 0, FailKind::Refused); }
    int searches = 0, probes = 0;

private:
    QString m_id;
};

// a web server that notes when each request came (on the test's clock) and answers it with `status`, or holds it
class SlowSite : public QObject {
public:
    explicit SlowSite(const QElapsedTimer &clock) : m_clock(clock)
    {
        server.listen(QHostAddress::LocalHost, 0);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    QByteArray &head = m_heads[s];
                    head += s->readAll();
                    if (!head.contains("\r\n\r\n")) return;
                    m_heads.remove(s);
                    came << m_clock.elapsed();
                    if (hold) held << s;
                    else answer(s, status);
                });
            }
        });
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }
    void release()
    {
        for (QTcpSocket *s : std::as_const(held))
            if (s) answer(s, 200);
        held.clear();
    }
    QTcpServer server;
    QList<qint64> came;
    QList<QPointer<QTcpSocket>> held;
    int status = 200;
    bool hold = false;

private:
    static void answer(QTcpSocket *s, int status)
    {
        s->write(QStringLiteral("HTTP/1.1 %1 X\r\nContent-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n[]")
                     .arg(status).toLatin1());
        s->disconnectFromHost();
    }
    const QElapsedTimer &m_clock;
    QHash<QTcpSocket *, QByteArray> m_heads;
};

struct Setup {
    QTemporaryDir dir;
    SimpleSettings settings;
    WebSearchPlugin plugin;
    QSignalSpy logs{&plugin, &NetworkPlugin::logMessage};
    explicit Setup(const QByteArray &builtin = "[]")
    {
        settings.setValue(wkeys::ProbeOnStart, false);
        PluginContext ctx;
        ctx.settings = &settings;
        ctx.dataDir = dir.path();
        plugin.setBuiltinProviders(builtin);
        plugin.init(ctx);
        QDir().mkpath(plugin.providersDir());
        plugin.start();
    }
    QString folder() const { return plugin.providersDir(); }
    QString inFolder(const QString &name) const { return folder() + QLatin1Char('/') + name; }
    bool install(const QByteArray &json, const QString &name)
    {
        QString error;
        const bool ok = plugin.installProviderFile(json, name, &error);
        if (!ok) qWarning("%s", qPrintable(error));
        return ok;
    }
    bool offered(const QString &id) const
    {
        for (const ServerEntry &e : plugin.servers())
            if (e.id == id) return e.isStatic;
        return false;
    }
    // [maps-618] the row of an index as the list has it (ServerEntry::removeReason & co.)
    ServerEntry entry(const QString &id) const
    {
        for (const ServerEntry &e : plugin.servers())
            if (e.id == id) return e;
        return ServerEntry();
    }
    QString lastLog() const { return logs.isEmpty() ? QString() : logs.last().first().toString(); }
    // [localidx-618] an index of the user's files on this computer (the servers of the tests) waits for the user's yes
    // in the window (tst_web_local): given here, as the window would
    void allowLocal()
    {
        QMap<QString, QString> keyById;
        for (const ServerEntry &e : plugin.servers())
            if (e.localAsk != LocalAsk::None) keyById.insert(e.id, e.localAskKey);
        plugin.answerLocalIndexes(keyById, true);
    }
    void search(quint32 id)
    {
        SearchQuery q;
        q.id = id;
        q.text = QStringLiteral("open movie");
        plugin.search(q);
    }
};

// [maps-review] a web server that answers every request with one body and keeps the request lines
class ReviewSite : public QObject {
public:
    explicit ReviewSite(const QByteArray &body) : m_body(body)
    {
        server.listen(QHostAddress::LocalHost, 0);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    QByteArray &head = m_heads[s];
                    head += s->readAll();
                    if (!head.contains("\r\n\r\n")) return;
                    lines << head.left(head.indexOf("\r\n"));
                    m_heads.remove(s);
                    s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(m_body.size())
                             + "\r\nConnection: close\r\n\r\n" + m_body);
                    s->disconnectFromHost();
                });
            }
        });
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }
    QTcpServer server;
    QList<QByteArray> lines;

private:
    QByteArray m_body;
    QHash<QTcpSocket *, QByteArray> m_heads;
};

// [maps-618] a web server whose answer depends on the path: `answer` gives the whole HTTP response for a request line
class AnswerSite : public QObject {
public:
    explicit AnswerSite(std::function<QByteArray(const QByteArray &path)> answer) : m_answer(std::move(answer))
    {
        server.listen(QHostAddress::LocalHost, 0);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    QByteArray &head = m_heads[s];
                    head += s->readAll();
                    if (!head.contains("\r\n\r\n")) return;
                    const QByteArray line = head.left(head.indexOf("\r\n"));
                    m_heads.remove(s);
                    paths << line.split(' ').value(1);
                    s->write(m_answer(paths.last()));
                    s->disconnectFromHost();
                });
            }
        });
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }
    static QByteArray json(const QByteArray &body)
    {
        return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    }
    static QByteArray redirect(const QByteArray &to)
    {
        return "HTTP/1.1 302 Found\r\nLocation: " + to + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    }
    QTcpServer server;
    QList<QByteArray> paths;

private:
    std::function<QByteArray(const QByteArray &)> m_answer;
    QHash<QTcpSocket *, QByteArray> m_heads;
};

#ifdef MX_TEST_TLS
// [maps-618] an https server of the test: a self-signed certificate for 127.0.0.1 made now (EC P-256), TLS over memory
// BIOs (as tests/netpolicy/tst_netsettings_web.cpp); every request is answered with `answer`
class TlsSite : public QObject {
public:
    explicit TlsSite(QByteArray answer) : m_answer(std::move(answer))
    {
        server.listen(QHostAddress::LocalHost, 0);
        EVP_PKEY *pkey = EVP_EC_gen("P-256");
        X509 *x = X509_new();
        if (pkey && x) {
            X509_set_version(x, 2);
            ASN1_INTEGER_set(X509_get_serialNumber(x), 7);
            X509_gmtime_adj(X509_getm_notBefore(x), -3600L);
            X509_gmtime_adj(X509_getm_notAfter(x), 86400L);
            X509_set_pubkey(x, pkey);
            X509_NAME *n = X509_get_subject_name(x);
            X509_NAME_add_entry_by_txt(n, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("127.0.0.1"), -1, -1, 0);
            X509_set_issuer_name(x, n);
            if (X509_sign(x, pkey, EVP_sha256()) > 0) {
                m_ctx = SSL_CTX_new(TLS_server_method());
                m_ok = m_ctx && SSL_CTX_use_certificate(m_ctx, x) == 1 && SSL_CTX_use_PrivateKey(m_ctx, pkey) == 1;
            }
        }
        X509_free(x);
        EVP_PKEY_free(pkey);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                auto c = std::make_shared<Conn>();
                c->sock = s;
                c->ssl = SSL_new(m_ctx);
                c->in = BIO_new(BIO_s_mem());
                c->out = BIO_new(BIO_s_mem());
                SSL_set_bio(c->ssl, c->in, c->out);
                SSL_set_accept_state(c->ssl);
                m_conns << c;
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, c] { pump(c); });
            }
        });
    }
    ~TlsSite() override
    {
        for (auto &c : m_conns) SSL_free(c->ssl);
        if (m_ctx) SSL_CTX_free(m_ctx);
    }
    bool ok() const { return m_ok && server.isListening(); }
    QString base() const { return QStringLiteral("https://127.0.0.1:%1").arg(server.serverPort()); }
    QTcpServer server;
    int requests = 0;

private:
    struct Conn {
        QPointer<QTcpSocket> sock;
        SSL *ssl = nullptr;
        BIO *in = nullptr, *out = nullptr;
        QByteArray plain;
        bool closed = false;
    };
    void flush(const std::shared_ptr<Conn> &c)
    {
        char buf[16384];
        int n;
        while ((n = BIO_read(c->out, buf, int(sizeof buf))) > 0)
            if (c->sock) c->sock->write(buf, n);
    }
    void pump(const std::shared_ptr<Conn> &c)
    {
        if (!c->sock || c->closed) return;
        const QByteArray raw = c->sock->readAll();
        BIO_write(c->in, raw.constData(), int(raw.size()));
        if (!SSL_is_init_finished(c->ssl)) {
            const int r = SSL_do_handshake(c->ssl);
            flush(c);
            if (r <= 0) {
                const int e = SSL_get_error(c->ssl, r);
                ERR_clear_error();
                if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) return;
                c->closed = true;
                c->sock->disconnectFromHost();
                return;
            }
        }
        char buf[16384];
        int n;
        while ((n = SSL_read(c->ssl, buf, int(sizeof buf))) > 0) c->plain.append(buf, n);
        ERR_clear_error();
        if (!c->plain.contains("\r\n\r\n")) { flush(c); return; }
        ++requests;
        SSL_write(c->ssl, m_answer.constData(), int(m_answer.size()));
        SSL_shutdown(c->ssl);
        flush(c);
        c->closed = true;
        c->sock->disconnectFromHost();
    }
    QByteArray m_answer;
    SSL_CTX *m_ctx = nullptr;
    bool m_ok = false;
    QList<std::shared_ptr<Conn>> m_conns;
};
#endif

// [maps-618] what an index found, as the search hands it on: every link of every hit
QStringList linksOf(const QSignalSpy &hits)
{
    QStringList links;
    for (const QList<QVariant> &h : hits)
        for (const SearchHit &x : h.at(1).value<QList<SearchHit>>())
            for (const SearchSource &src : x.sources) {
                links << src.uri;
                for (const char *key : {"torrentUrl", "detailsUrl"})
                    if (src.extra.contains(QLatin1String(key))) links << src.extra.value(QLatin1String(key)).toString();
            }
    return links;
}
QStringList namesOf(const QSignalSpy &hits)
{
    QStringList names;
    for (const QList<QVariant> &h : hits)
        for (const SearchHit &x : h.at(1).value<QList<SearchHit>>()) names << x.fileName;
    return names;
}

// [maps-618] one side only: servers of the test on this computer that stand for the internet
// (mx::netpolicy::setOutsideForTest(), test builds only) for the time of a row
struct Outside {
    explicit Outside(const QStringList &hostsOrEndpoints) { mx::netpolicy::setOutsideForTest(hostsOrEndpoints); }
    ~Outside() { mx::netpolicy::setOutsideForTest({}); }
    Outside(const Outside &) = delete;
    Outside &operator=(const Outside &) = delete;
};
QString endpointOf(const QTcpServer &server) { return QStringLiteral("127.0.0.1:%1").arg(server.serverPort()); }

// [maps-618] the lines the web module logs during a row (category mx.web)
QStringList g_webLog;
QtMessageHandler g_otherHandler = nullptr;
void noteWebLog(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (ctx.category && qstrcmp(ctx.category, "mx.web") == 0) g_webLog << msg;
    if (g_otherHandler) g_otherHandler(type, ctx, msg);
}
struct WebLog {
    WebLog()
    {
        g_webLog.clear();
        g_otherHandler = qInstallMessageHandler(noteWebLog);
    }
    ~WebLog() { qInstallMessageHandler(g_otherHandler); }
    bool has(const char *text) const
    {
        return std::any_of(g_webLog.cbegin(), g_webLog.cend(), [text](const QString &l) { return l.contains(QLatin1String(text)); });
    }
};

const char kHash1[] = "0123456789abcdef0123456789abcdef01234567";
const char kHash2[] = "1123456789abcdef0123456789abcdef01234567";
const QString kMix = QStringLiteral(": an index cannot mix addresses of this computer or its network with addresses on the internet");
const char kOutsideAsksHome[] = "not sent: an index of the internet cannot ask this computer or its network";
const char kHomeAsksOutside[] = "not sent: an index of this computer or its network cannot ask the internet";

// a definition with a page and, when given, a details request (the fields of definition(), and "id" of a row)
QJsonObject sided(const QString &id, const QString &page, const QString &details = QString())
{
    QJsonObject o = QJsonDocument::fromJson(definition(id)).object();
    QJsonObject rq = o.value(QStringLiteral("request")).toObject();
    rq.insert(QStringLiteral("url"), page);
    o.insert(QStringLiteral("request"), rq);
    if (!details.isEmpty()) o.insert(QStringLiteral("details"), QJsonObject{{QStringLiteral("url"), details}, {QStringLiteral("maxItems"), 1}});
    return o;
}
bool parsed(const QJsonObject &o, ProviderDef *def, QString *error)
{
    error->clear();
    return parseProviderDef(o, def, error);
}
// the records an index delivered
QList<TorrentRecord> recordsOf(const QSignalSpy &rows)
{
    QList<TorrentRecord> all;
    for (const QList<QVariant> &r : rows) all += r.at(1).value<QList<TorrentRecord>>();
    return all;
}
// a site answering rows at /s (with links to `linkBase`), details at /d and /c, and the rest per `more`
QByteArray rowsAnswer(const QString &linkBase, const QByteArray &secret = "token-of-the-user")
{
    const QByteArray b = linkBase.toLatin1();
    return AnswerSite::json("[{\"name\":\"open movie\",\"id\":\"1\",\"info_hash\":\"" + QByteArray(kHash1) + "\",\"secret\":\"" + secret
                            + "\",\"torrent\":\"" + b + "/t/1.torrent\",\"http\":\"" + b + "/f/1.mkv\",\"page\":\"" + b + "/p/1\"}]");
}

// [mac-617] the time each request of the provider starts (ms of `clock`), as it asks the access manager for it
class StartsNam : public QNetworkAccessManager {
public:
    QElapsedTimer clock;
    QList<qint64> starts, ends;   // [mac-617] ends: when each reply finished, in the order they finished
    StartsNam()
    {
        clock.start();
        connect(this, &QNetworkAccessManager::finished, this, [this] { ends << clock.elapsed(); });
    }

protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &req, QIODevice *data) override
    {
        starts << clock.elapsed();
        return QNetworkAccessManager::createRequest(op, req, data);
    }
};

// [maps-618] round 4: a site with a page of `items` rows at /s and their details at /d/<id>; details requests are held
// until released (hold), the page too with holdPages. `most`: the most requests held at once; `connections`: the most
// connections open at once (a closed one may be seen late: for the log only)
class HoldSite : public QObject {
public:
    explicit HoldSite(int items, bool hold = true) : m_items(items), m_hold(hold)
    {
        clock.start();
        server.listen(QHostAddress::LocalHost, 0);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                connections = std::max(connections, ++m_open);
                connect(s, &QTcpSocket::disconnected, this, [this, s] { --m_open; s->deleteLater(); });
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    QByteArray &head = m_heads[s];
                    head += s->readAll();
                    if (!head.contains("\r\n\r\n")) return;
                    const QByteArray path = head.left(head.indexOf("\r\n")).split(' ').value(1);
                    m_heads.remove(s);
                    came << clock.elapsed();
                    const bool detail = path.startsWith("/d/");
                    if (detail) ++details;
                    if ((detail && m_hold) || (!detail && holdPages)) {
                        held << qMakePair(QPointer<QTcpSocket>(s), detail);
                        most = std::max(most, heldCount());
                        return;
                    }
                    answer(s, detail);
                });
            }
        });
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }
    int heldCount() const
    {
        return int(std::count_if(held.cbegin(), held.cend(), [](const auto &h) { return !h.first.isNull(); }));
    }
    void releaseOne()
    {
        while (!held.isEmpty()) {
            const auto h = held.takeFirst();
            if (h.first) { answer(h.first, h.second); return; }
        }
    }
    QTcpServer server;
    QElapsedTimer clock;
    QList<qint64> came;
    QList<QPair<QPointer<QTcpSocket>, bool>> held;
    QByteArray detailsBody = "{\"x\":1}";
    bool holdPages = false;
    int details = 0;
    int most = 0;
    int connections = 0;

private:
    void answer(QTcpSocket *s, bool detail)
    {
        QByteArray body;
        if (detail) {
            body = detailsBody;
        } else {
            body = "[";
            for (int i = 0; i < m_items; ++i)
                body += QByteArray(i ? "," : "") + "{\"name\":\"open movie " + QByteArray::number(i) + "\",\"id\":\"" + QByteArray::number(i)
                        + "\",\"h\":\"" + QByteArray::number(i, 16).rightJustified(40, 'a') + "\"}";
            body += "]";
        }
        s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
        s->disconnectFromHost();
    }
    int m_items;
    bool m_hold;
    int m_open = 0;
    QHash<QTcpSocket *, QByteArray> m_heads;
};

// a definition of a site of HoldSite: its page and, with maxItems > 0, a details request per row
QJsonObject detailsDefinition(const QString &id, const QString &base, int minIntervalMs, int maxItems)
{
    QJsonObject o{{QStringLiteral("id"), id},
                  {QStringLiteral("request"), QJsonObject{{QStringLiteral("url"), base + QStringLiteral("/s?q={query}")}}},
                  {QStringLiteral("limits"), QJsonObject{{QStringLiteral("minIntervalMs"), minIntervalMs}}},
                  {QStringLiteral("response"), QJsonObject{{QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QStringLiteral("name")},
                                                                                                    {QStringLiteral("infoHash"), QStringLiteral("h")}}}}}};
    if (maxItems > 0)
        o.insert(QStringLiteral("details"), QJsonObject{{QStringLiteral("url"), base + QStringLiteral("/d/{id}")}, {QStringLiteral("maxItems"), maxItems}});
    return o;
}

// a details answer whose file list takes a while to read: 10000 files, each name tried by a filter that backtracks
// (about 0.2 ms each on Linux: some 2 s in all, within kParseBudgetMs; slower machines may reach the budget, which
// the row does not mind)
QJsonObject slowFilesDefinition(const QString &base)
{
    QJsonObject o = detailsDefinition(QStringLiteral("r4-files"), base, 0, 1);
    QJsonObject rsp = o.value(QStringLiteral("response")).toObject();
    rsp.insert(QStringLiteral("files"), QJsonObject{{QStringLiteral("items"), QStringLiteral("details.result[]")},
                                                    {QStringLiteral("path"), QStringLiteral("name")},
                                                    {QStringLiteral("filter"), QJsonObject{{QStringLiteral("field"), QStringLiteral("name")},
                                                                                           {QStringLiteral("regex"), QStringLiteral("^(a|aa)*$")}}}});
    o.insert(QStringLiteral("response"), rsp);
    return o;
}
QByteArray slowFilesBody()
{
    QByteArray body = "{\"result\":[";
    for (int i = 0; i < 10000; ++i) body += QByteArray(i ? "," : "") + "{\"name\":\"" + QByteArray(22, 'a') + "!\"}";
    return body + "]}";
}
} // namespace

class TstWebActions : public QObject {
    Q_OBJECT
private slots:
    // ------------------------------------------------------------------------------------------------ Remove
    // (d, f) the one file goes and nothing else: the folder stays (also when it is empty then), every other file keeps its
    // bytes; the index is gone from the list and from searches at once, its on/off goes, and it does not come back
    void removeDeletesTheOneFileAndNothingElse()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("mine.json")));
        QVERIFY(s.install(list({definition(QStringLiteral("two1")), definition(QStringLiteral("two2"))}), QStringLiteral("two.json")));
        QVERIFY(write(s.inFolder(QStringLiteral("notes.txt")), "my notes"));
        QVERIFY(write(s.inFolder(QStringLiteral("broken.json")), "{ not json"));   // a fault elsewhere: the on/off goes all the same
        QVERIFY(QDir().mkpath(s.inFolder(QStringLiteral("keep"))));
        QVERIFY(write(s.inFolder(QStringLiteral("keep/mine.json")), definition(QStringLiteral("mine"))));   // not read: no subfolders
        s.plugin.reloadProviders();
        s.plugin.disconnectServer(QStringLiteral("mine"));   // something kept under its id
        QVERIFY(s.settings.value(wkeys::ProviderEnabled).toMap().contains(QStringLiteral("mine")));
        QVERIFY(s.offered(QStringLiteral("mine")));
        QMap<QString, QByteArray> before = snapshot(s.dir.path());
        s.plugin.removeServer(QStringLiteral("mine"));
        QVERIFY(!s.plugin.backend(QStringLiteral("mine")));
        QVERIFY(!s.offered(QStringLiteral("mine")));
        for (const ServerEntry &e : s.plugin.servers()) QVERIFY(e.id != QLatin1String("mine"));
        QVERIFY(!s.settings.value(wkeys::ProviderEnabled).toMap().contains(QStringLiteral("mine")));
        QCOMPARE(s.lastLog(), QStringLiteral("Web search: index \u00abmine\u00bb removed, \u00ab") + s.inFolder(QStringLiteral("mine.json")) + QStringLiteral("\u00bb deleted"));
        before.remove(QStringLiteral("providers.d/mine.json"));
        QCOMPARE(snapshot(s.dir.path()), before);   // the folder, the other files, the subfolder: as they were
        // the last file of the folder: the folder stays
        QVERIFY(QFile::remove(s.inFolder(QStringLiteral("two.json"))) && QFile::remove(s.inFolder(QStringLiteral("notes.txt")))
                && QFile::remove(s.inFolder(QStringLiteral("broken.json"))) && QDir(s.inFolder(QStringLiteral("keep"))).removeRecursively());
        QVERIFY(s.install(definition(QStringLiteral("last")), QStringLiteral("last.json")));
        s.plugin.removeServer(QStringLiteral("last"));
        QVERIFY(!QFile::exists(s.inFolder(QStringLiteral("last.json"))));
        QVERIFY(QFileInfo(s.folder()).isDir());
        // the next start: not there
        SimpleSettings settings;
        settings.setValue(wkeys::ProbeOnStart, false);
        WebSearchPlugin again;
        again.setBuiltinProviders("[]");
        PluginContext ctx;
        ctx.settings = &settings;
        ctx.dataDir = s.dir.path();
        again.init(ctx);
        QVERIFY(!again.backend(QStringLiteral("mine")) && !again.backend(QStringLiteral("last")));
    }

    // (b) exactly one definition: a file with two is not offered and not deleted; the index stays as it is
    void aFileWithTwoDefinitionsStays()
    {
        Setup s;
        QVERIFY(s.install(list({definition(QStringLiteral("two1")), definition(QStringLiteral("two2"))}), QStringLiteral("two.json")));
        const QByteArray bytes = read(s.inFolder(QStringLiteral("two.json")));
        QVERIFY(!s.offered(QStringLiteral("two1")) && !s.offered(QStringLiteral("two2")));
        QCOMPARE(s.plugin.removableFile(QStringLiteral("two1")), RemoveReason::SharesItsFile);
        s.plugin.removeServer(QStringLiteral("two1"));
        QCOMPARE(read(s.inFolder(QStringLiteral("two.json"))), bytes);
        QVERIFY(s.plugin.backend(QStringLiteral("two1")) && s.plugin.backend(QStringLiteral("two1"))->isEnabled());
        QCOMPARE(s.lastLog(), QStringLiteral("Web search: index \u00abtwo1\u00bb not removed: its file defines other indexes too, or is a link"));
    }

    // (b) decided again at the moment of deleting: the file was edited after the list offered Remove. [maps-618] The
    // refusal is in the row at once, typed: the reason and the file's name (ServerEntry::removeReason, removeFile)
    void decidedAgainWhenDeleting()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("mine.json")));
        QVERIFY(s.offered(QStringLiteral("mine")));
        QCOMPARE(s.entry(QStringLiteral("mine")).removeReason, RemoveReason::Removable);
        QCOMPARE(s.entry(QStringLiteral("mine")).removeFile, QStringLiteral("mine.json"));
        const QString file = s.inFolder(QStringLiteral("mine.json"));
        struct Edit { QByteArray bytes; QString why; RemoveReason reason; QString file; };
        const QList<Edit> edits{
            {definition(QStringLiteral("other")), QStringLiteral("no file of yours defines it now"), RemoveReason::Gone, QString()},
            {"{ broken", QStringLiteral("no file of yours defines it now"), RemoveReason::Gone, QString()},
            {list({definition(QStringLiteral("mine")), definition(QStringLiteral("more"))}), QStringLiteral("its file defines other indexes too, or is a link"),
             RemoveReason::SharesItsFile, QStringLiteral("mine.json")}};
        for (const Edit &e : edits) {
            QVERIFY(write(file, e.bytes));             // edited by hand: the list is not built again
            s.plugin.removeServer(QStringLiteral("mine"));
            QCOMPARE(read(file), e.bytes);
            QVERIFY(s.plugin.backend(QStringLiteral("mine")));
            QCOMPARE(s.lastLog(), QStringLiteral("Web search: index \u00abmine\u00bb not removed: ") + e.why);
            QVERIFY(!s.offered(QStringLiteral("mine")));
            QCOMPARE(s.entry(QStringLiteral("mine")).removeReason, e.reason);
            QCOMPARE(s.entry(QStringLiteral("mine")).removeFile, e.file);
        }
    }

    // (b) named by another file of the user too (here <dataDir>/providers.json): deleting one would not remove it
    void namedByAnotherFileStays()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("mine.json")));
        QVERIFY(write(s.dir.filePath(QStringLiteral("providers.json")), "[{\"id\":\"mine\",\"name\":\"Mine renamed\"}]"));
        s.plugin.reloadProviders();
        QVERIFY(s.plugin.backend(QStringLiteral("mine")) && s.plugin.backend(QStringLiteral("mine"))->isUserDefined());
        QVERIFY(!s.offered(QStringLiteral("mine")));
        s.plugin.removeServer(QStringLiteral("mine"));
        QVERIFY(QFile::exists(s.inFolder(QStringLiteral("mine.json"))) && QFile::exists(s.dir.filePath(QStringLiteral("providers.json"))));
        QCOMPARE(s.lastLog(), QStringLiteral("Web search: index \u00abmine\u00bb not removed: more than one of your files names it"));
    }

    // (c) never the program's own: a built-in index, also when a file of the user has its id (that file only changes
    // the built-in: the built-in is the base and the user's fields win); never <dataDir>/providers.json
    void neverTheProgramsOwn()
    {
        Setup s("[" + definition(QStringLiteral("built")) + "]");
        QVERIFY(write(s.inFolder(QStringLiteral("built.json")), "{\"id\":\"built\",\"name\":\"Renamed\"}"));
        QVERIFY(write(s.dir.filePath(QStringLiteral("providers.json")), definition(QStringLiteral("solo"))));
        s.plugin.reloadProviders();
        QCOMPARE(s.plugin.backend(QStringLiteral("built"))->displayName(), QStringLiteral("Renamed"));
        QVERIFY(!s.plugin.backend(QStringLiteral("built"))->isUserDefined());
        QVERIFY(s.plugin.backend(QStringLiteral("solo"))->isUserDefined());
        QVERIFY(!s.offered(QStringLiteral("built")) && !s.offered(QStringLiteral("solo")));
        s.plugin.removeServer(QStringLiteral("built"));
        QCOMPARE(s.lastLog(), QStringLiteral("Web search: index \u00abbuilt\u00bb not removed: it is built in, or your file only changes a built-in index"));
        s.plugin.removeServer(QStringLiteral("solo"));
        QCOMPARE(s.lastLog(), QStringLiteral("Web search: index \u00absolo\u00bb not removed: it is defined in providers.json, which is never deleted"));
        QVERIFY(QFile::exists(s.inFolder(QStringLiteral("built.json"))) && QFile::exists(s.dir.filePath(QStringLiteral("providers.json"))));
        QVERIFY(s.plugin.backend(QStringLiteral("built"))->isEnabled() && s.plugin.backend(QStringLiteral("solo"))->isEnabled());
    }

    // (a) only a regular file whose canonical path is in the canonical folder: a link is not followed and not deleted
    // through, a folder that is a link is refused
    void linksAreNeverDeletedThrough()
    {
#ifdef Q_OS_WIN
        QSKIP("links of the folder: run under Linux and macOS (Windows makes .lnk shortcuts, read as no definition)");
#endif
        Setup s;
        QTemporaryDir outside;
        const QString target = outside.filePath(QStringLiteral("outside.json"));
        QVERIFY(write(target, definition(QStringLiteral("outside"))));
        QVERIFY(QFile::link(target, s.inFolder(QStringLiteral("outside.json"))));
        QVERIFY(write(s.inFolder(QStringLiteral("real.txt")), definition(QStringLiteral("inner"))));   // not a *.json: read only through the link
        QVERIFY(QFile::link(s.inFolder(QStringLiteral("real.txt")), s.inFolder(QStringLiteral("inner.json"))));
        s.plugin.reloadProviders();
        const QMap<QString, QByteArray> before = snapshot(s.dir.path());
        const QMap<QString, QByteArray> beforeOutside = snapshot(outside.path());
        for (const char *id : {"outside", "inner"}) {
            QVERIFY(s.plugin.backend(QLatin1String(id)));   // the plugin reads through the link
            QVERIFY(!s.offered(QLatin1String(id)));
            s.plugin.removeServer(QLatin1String(id));
            QCOMPARE(s.lastLog(), QStringLiteral("Web search: index \u00ab%1\u00bb not removed: its file defines other indexes too, or is a link").arg(QLatin1String(id)));
        }
        QCOMPARE(snapshot(s.dir.path()), before);
        QCOMPARE(snapshot(outside.path()), beforeOutside);
        // the folder itself a link (to a folder that holds one definition alone)
        Setup t;
        QTemporaryDir elsewhere;
        QVERIFY(QDir(t.folder()).removeRecursively());
        QVERIFY(write(elsewhere.filePath(QStringLiteral("solo.json")), definition(QStringLiteral("solo"))));
        QVERIFY(QFile::link(elsewhere.path(), t.folder()));
        t.plugin.reloadProviders();
        QVERIFY(t.plugin.backend(QStringLiteral("solo")));
        QVERIFY(!t.offered(QStringLiteral("solo")));
        t.plugin.removeServer(QStringLiteral("solo"));
        QVERIFY(QFile::exists(elsewhere.filePath(QStringLiteral("solo.json"))));
        QCOMPARE(t.lastLog(), QStringLiteral("Web search: index \u00absolo\u00bb not removed: the folder of your definitions is missing or a link"));
    }

    // (e) a delete that fails (a folder that cannot be written): the index stays listed, the messages say so
    void aFailedDeleteSaysSo()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("mine.json")));
        const QFileDevice::Permissions was = QFile::permissions(s.folder());
        QVERIFY(QFile::setPermissions(s.folder(), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const bool canWrite = write(s.inFolder(QStringLiteral("probe.tmp")), "x");
        if (canWrite) {
            QFile::remove(s.inFolder(QStringLiteral("probe.tmp")));
            QFile::setPermissions(s.folder(), was);
            QSKIP("this account writes into a folder without write rights (root, or a file system without them)");
        }
        s.plugin.removeServer(QStringLiteral("mine"));
        QFile::setPermissions(s.folder(), was);
        QVERIFY(QFile::exists(s.inFolder(QStringLiteral("mine.json"))));
        QVERIFY(s.plugin.backend(QStringLiteral("mine")));
        const QString line = s.lastLog();
        QVERIFY2(line.startsWith(QStringLiteral("Web search: cannot delete \u00ab") + s.inFolder(QStringLiteral("mine.json")) + QStringLiteral("\u00bb: ")), qPrintable(line));
        // [maps-618] the row says it at once, typed, with the system's words; the next list built offers Remove again
        const ServerEntry e = s.entry(QStringLiteral("mine"));
        QCOMPARE(e.removeReason, RemoveReason::DeleteFailed);
        QCOMPARE(e.removeFile, QStringLiteral("mine.json"));
        QVERIFY(!e.removeError.isEmpty() && line.endsWith(e.removeError));
        QVERIFY(!e.isStatic);
        s.plugin.reloadProviders();
        QVERIFY(s.offered(QStringLiteral("mine")));
    }

    // (g) the name of an installed file comes from the id, made safe: only [A-Za-z0-9._-], and a Windows device name
    // (CON, PRN, AUX, NUL, COM0-9, LPT0-9, with any extension) gets a "_" before it, and so does a name that begins with
    // a dot (a hidden file, never read). Remove deletes by what the file holds, never by a name made from the id
    // [maps-3] an id may be of any script (users have such ids of their own: an update keeps them); refused only what is
    // dangerous where an id is used: control and invisible characters, "/" and "\\", over 64 characters, empty. By an
    // install and by the reader of a file placed by hand, with a plain message
    void idsArePlain()
    {
        Setup s;
        const QString refusedWords = QStringLiteral("a provider id has no control or invisible characters, no unassigned ones, no \"/\" and no \"\\\"");
        const QList<std::pair<QString, QString>> refused{
            {QStringLiteral("tab\there"), refusedWords},           {QStringLiteral("a\u001B[31mb"), refusedWords},   // control
            {QStringLiteral("a\u202Eb"), refusedWords},            {QStringLiteral("a\u200Bb"), refusedWords},       // direction mark, zero width
            {QStringLiteral("a\uE000b"), refusedWords},            {QStringLiteral("a\u2028b"), refusedWords},       // private use, line separator
            {QString(QChar(0xD800)) + QStringLiteral("x"), refusedWords},                                             // half of a pair
            {QStringLiteral("a/b"), refusedWords},                  {QStringLiteral("C:\\x"), refusedWords},
            {QString(65, QLatin1Char('i')), QStringLiteral("provider id longer than 64 characters")},
            {QString(), QStringLiteral("provider without id")}};
        for (const auto &[id, why] : refused) {
            QString error;
            QVERIFY2(!s.plugin.installProviderFile(definition(id), QStringLiteral("x.json"), &error), qPrintable(id));
            QVERIFY2(error.contains(why), qPrintable(error));
            QVERIFY(id.isEmpty() || !s.plugin.backend(id));
        }
        QVERIFY(QDir(s.folder()).entryList(QDir::Files).isEmpty());
        const QStringList accepted{QStringLiteral("M\u00F3j indeks"), QStringLiteral("\u0442\u043E\u0440\u0440\u0435\u043D\u0442\u044B"),
                                   QStringLiteral("1337x+"), QStringLiteral("my_index (test)"), QString(64, QLatin1Char('i'))};
        for (const QString &id : accepted)
            QVERIFY2(s.install(definition(id), QStringLiteral("x.json")) && s.offered(id), qPrintable(id));
        QVERIFY(write(s.inFolder(QStringLiteral("byhand.json")), definition(QStringLiteral("by/hand"))));
        s.plugin.reloadProviders();
        QVERIFY(!s.plugin.backend(QStringLiteral("by/hand")));
        for (const QString &id : accepted) QVERIFY2(s.plugin.backend(id), qPrintable(id));   // read again after the reload
    }

    // [maps-3] two ids of which nothing is left in a file name ("торренты", "музыка"): index.json and index-2.json, both
    // listed, each removed alone
    void twoIdsOfAnotherScript()
    {
        Setup s;
        const QString one = QStringLiteral("\u0442\u043E\u0440\u0440\u0435\u043D\u0442\u044B"), two = QStringLiteral("\u043C\u0443\u0437\u044B\u043A\u0430");
        QVERIFY(s.install(definition(one), QStringLiteral("x.json")));
        QVERIFY(s.install(definition(two), QStringLiteral("x.json")));
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files), (QStringList{QStringLiteral("index-2.json"), QStringLiteral("index.json")}));
        QVERIFY(s.offered(one) && s.offered(two));
        s.plugin.removeServer(one);
        QVERIFY(!s.plugin.backend(one) && s.plugin.backend(two));
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files), QStringList{QStringLiteral("index-2.json")});
        s.plugin.removeServer(two);
        QVERIFY(!s.plugin.backend(two));
        QVERIFY(QDir(s.folder()).entryList(QDir::Files).isEmpty());
    }

    // [maps-3] an id with a space, a symbol and a letter of another language, end to end: install, list, map, search,
    // Switch Off and On (the setting written and read again), Try Now, Remove. The log marks it as the user's
    void anIdOfAnyScriptEndToEnd()
    {
        QElapsedTimer clock;
        clock.start();
        SlowSite site(clock);
        Setup s;
        const QString id = QStringLiteral("a b+\u00FC");
        QVERIFY(s.install(definition(id, site.base()), QStringLiteral("x.json")));
        s.allowLocal();   // [localidx-618]
        QVERIFY(QFile::exists(s.inFolder(QStringLiteral("a_b__.json"))));
        QVERIFY(s.offered(id));
        const auto node = [&s, &id] {
            for (const MapNode &n : s.plugin.networkMap().nodes)
                if (n.id == id) return true;
            return false;
        };
        QVERIFY(node());
        QTRY_COMPARE(site.came.size(), 1);             // a new index is asked once when it is installed
        QTRY_VERIFY(s.plugin.backend(id)->health().state == BackendState::Ok);
        s.search(1);
        QTRY_COMPARE(site.came.size(), 2);
        const NetworkMap m = s.plugin.networkMap();
        QVERIFY(!m.runs.isEmpty() && std::any_of(m.runs.first().steps.cbegin(), m.runs.first().steps.cend(), [&id](const MapStep &st) { return st.node == id; }));
        s.plugin.disconnectServer(id);
        QCOMPARE(s.settings.value(wkeys::ProviderEnabled).toMap().value(id).toBool(), false);
        s.plugin.reloadProviders();
        QVERIFY(!s.plugin.backend(id)->isEnabled());   // read again
        s.plugin.connectServer(id);
        QCOMPARE(s.settings.value(wkeys::ProviderEnabled).toMap().value(id).toBool(), true);
        s.plugin.reloadProviders();
        QVERIFY(s.plugin.backend(id)->isEnabled());
        site.status = 500;
        s.plugin.backend(id)->probe();
        QTRY_VERIFY(s.plugin.backend(id)->isFailing());
        const int before = int(site.came.size());
        s.plugin.connectServer(id);                    // Try Now
        QTRY_COMPARE(int(site.came.size()), before + 1);
        s.plugin.removeServer(id);
        QVERIFY(!s.plugin.backend(id) && !node());
        QCOMPARE(s.lastLog(), QStringLiteral("Web search: index \u00ab") + id + QStringLiteral("\u00bb removed, \u00ab") + s.inFolder(QStringLiteral("a_b__.json")) + QStringLiteral("\u00bb deleted"));
    }

    void fileNamesFromIds()
    {
        Setup s;
        const QList<std::pair<QString, QString>> names{{QStringLiteral("con"), QStringLiteral("_con.json")},
                                                       {QStringLiteral("NUL.x"), QStringLiteral("_NUL.x.json")},
                                                       {QStringLiteral("lpt9"), QStringLiteral("_lpt9.json")},
                                                       {QStringLiteral("com1"), QStringLiteral("_com1.json")},
                                                       {QStringLiteral("console"), QStringLiteral("console.json")},
                                                       {QStringLiteral("a."), QStringLiteral("a..json")},
                                                       {QStringLiteral("my index"), QStringLiteral("my_index.json")}};
        const QDir parent(QFileInfo(s.dir.path()).absolutePath());
        const QStringList escapedBefore = parent.entryList({QStringLiteral("*escape*")}, QDir::AllEntries | QDir::Hidden);
        for (const auto &[id, file] : names) {
            QVERIFY(s.install(definition(id), QStringLiteral("x.json")));
            QVERIFY2(QFile::exists(s.inFolder(file)), qPrintable(file));
            QVERIFY(s.offered(id));
        }
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files).size(), names.size());
        for (const auto &[id, file] : names) {
            s.plugin.removeServer(id);
            QVERIFY2(!QFile::exists(s.inFolder(file)) && !s.plugin.backend(id), qPrintable(id));
        }
        QVERIFY(QDir(s.folder()).entryList(QDir::Files).isEmpty());
        QCOMPARE(parent.entryList({QStringLiteral("*escape*")}, QDir::AllEntries | QDir::Hidden), escapedBefore);   // nothing outside
        // a file of several definitions takes the name it came with, without its folders; a free name is in the folder too
        QVERIFY(s.install(list({definition(QStringLiteral("p1")), definition(QStringLiteral("p2"))}), QStringLiteral("../../escape-pair.json")));
        QVERIFY(s.install(list({definition(QStringLiteral("q1")), definition(QStringLiteral("q2"))}), QStringLiteral("../../escape-pair.json")));
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files), (QStringList{QStringLiteral("escape-pair-2.json"), QStringLiteral("escape-pair.json")}));
        QCOMPARE(parent.entryList({QStringLiteral("*escape*")}, QDir::AllEntries | QDir::Hidden), escapedBefore);
    }

    // ------------------------------------------------------------------------------------------------ Install
    // [maps-3] an install never destroys a definition the incoming file does not replace itself, and never writes outside
    // providers.d. An update of the user's own index (the file of that name defines no id but those coming in) replaces it
    void anUpdateReplacesTheUsersOwnFile()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("mine.json")));
        QVERIFY(s.install(definition(QStringLiteral("mine"), QStringLiteral("https://new.example")), QStringLiteral("x.json")));
        QVERIFY(read(s.inFolder(QStringLiteral("mine.json"))).contains("new.example"));
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files), QStringList{QStringLiteral("mine.json")});
        QCOMPARE(s.lastLog(), QStringLiteral("Web search: provider definition \u00ab") + s.inFolder(QStringLiteral("mine.json")) + QStringLiteral("\u00bb replaced"));
        // a file that held a part of what comes in is an update too
        QVERIFY(write(s.inFolder(QStringLiteral("pair.json")), list({definition(QStringLiteral("two1"))})));
        QVERIFY(s.install(list({definition(QStringLiteral("two1")), definition(QStringLiteral("two2"))}), QStringLiteral("pair.json")));
        QVERIFY(read(s.inFolder(QStringLiteral("pair.json"))).contains("two2"));
        QVERIFY(!QFile::exists(s.inFolder(QStringLiteral("pair-2.json"))));
    }

    // a file of that name with an id that does not come in is kept byte for byte: the new file lands beside it
    // (<name>-2.json, -3 ...), and the log names both; at most 100 names are tried
    void aFileWithAnotherIdIsKept()
    {
        Setup s;
        QVERIFY(write(s.inFolder(QStringLiteral("pair.json")), list({definition(QStringLiteral("other"))})));
        QVERIFY(write(s.inFolder(QStringLiteral("two1.json")), list({definition(QStringLiteral("two1")), definition(QStringLiteral("extra"))})));
        const QByteArray pair = read(s.inFolder(QStringLiteral("pair.json"))), two1 = read(s.inFolder(QStringLiteral("two1.json")));
        QVERIFY(s.install(list({definition(QStringLiteral("two1")), definition(QStringLiteral("two2"))}), QStringLiteral("pair.json")));
        QCOMPARE(read(s.inFolder(QStringLiteral("pair.json"))), pair);
        QVERIFY(read(s.inFolder(QStringLiteral("pair-2.json"))).contains("two2"));
        QVERIFY(s.install(definition(QStringLiteral("two1")), QStringLiteral("x.json")));   // two1.json also defines "extra"
        QCOMPARE(read(s.inFolder(QStringLiteral("two1.json"))), two1);
        QVERIFY(QFile::exists(s.inFolder(QStringLiteral("two1-2.json"))));
        bool keptSaid = false;
        for (const QList<QVariant> &l : std::as_const(s.logs))
            keptSaid = keptSaid || l.first().toString() == QStringLiteral("Web search: \u00ab") + s.inFolder(QStringLiteral("two1.json"))
                                                                   + QStringLiteral("\u00bb was kept (it holds other definitions, cannot be read, or is a link); the new definition is in \u00ab")
                                                                   + s.inFolder(QStringLiteral("two1-2.json")) + QStringLiteral("\u00bb");
        QVERIFY(keptSaid);
        // no free name among 100: refused, nothing written
        Setup t;
        for (int n = 1; n <= 100; ++n)
            QVERIFY(write(t.inFolder(n == 1 ? QStringLiteral("full.json") : QStringLiteral("full-%1.json").arg(n)), definition(QStringLiteral("x%1").arg(n))));
        QString error;
        QVERIFY(!t.plugin.installProviderFile(definition(QStringLiteral("full")), QString(), &error));
        QCOMPARE(error, QStringLiteral("no free file name in the folder of your definitions"));
        QCOMPARE(QDir(t.folder()).entryList(QDir::Files).size(), 100);
    }

    // a file of that name that cannot be read as definitions, or is a link (also one that points nowhere), is never
    // replaced and never followed
    void anUnreadableFileAndALinkAreKept()
    {
        Setup s;
        QVERIFY(write(s.inFolder(QStringLiteral("mine.json")), "{ broken"));
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("x.json")));
        QCOMPARE(read(s.inFolder(QStringLiteral("mine.json"))), QByteArray("{ broken"));
        QVERIFY(QFile::exists(s.inFolder(QStringLiteral("mine-2.json"))));
#ifdef Q_OS_WIN
        QSKIP("the links: run under Linux and macOS (the file that cannot be read was checked)");
#endif
        QTemporaryDir outside;
        const QString target = outside.filePath(QStringLiteral("linked.json"));
        QVERIFY(write(target, definition(QStringLiteral("linked"))));   // the same id: an update, if it were followed
        QVERIFY(QFile::link(target, s.inFolder(QStringLiteral("linked.json"))));
        QVERIFY(QFile::link(outside.filePath(QStringLiteral("nowhere.json")), s.inFolder(QStringLiteral("nowhere.json"))));
        const QByteArray before = read(target);
        QVERIFY(s.install(definition(QStringLiteral("linked"), QStringLiteral("https://new.example")), QStringLiteral("x.json")));
        QVERIFY(s.install(definition(QStringLiteral("nowhere")), QStringLiteral("x.json")));
        QCOMPARE(read(target), before);
        QVERIFY(!QFile::exists(outside.filePath(QStringLiteral("nowhere.json"))));
        QVERIFY(QFileInfo(s.inFolder(QStringLiteral("linked.json"))).isSymLink() && QFileInfo(s.inFolder(QStringLiteral("nowhere.json"))).isSymLink());
        QVERIFY(read(s.inFolder(QStringLiteral("linked-2.json"))).contains("new.example"));
        QVERIFY(QFile::exists(s.inFolder(QStringLiteral("nowhere-2.json"))));
        // the folder itself a link: no install
        Setup t;
        QTemporaryDir elsewhere;
        QVERIFY(QDir(t.folder()).removeRecursively());
        QVERIFY(QFile::link(elsewhere.path(), t.folder()));
        QString error;
        QVERIFY(!t.plugin.installProviderFile(definition(QStringLiteral("solo")), QString(), &error));
        QCOMPARE(error, QStringLiteral("the folder of your definitions is a link"));
        QVERIFY(QDir(elsewhere.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).isEmpty());
        // a file where the folder should be: no install, and the error names the folder (a text the interface translates)
        Setup u;
        QVERIFY(QDir(u.folder()).removeRecursively());
        QVERIFY(write(u.folder(), QByteArray("not a folder")));
        error.clear();
        QVERIFY(!u.plugin.installProviderFile(definition(QStringLiteral("solo")), QString(), &error));
        QCOMPARE(error, QStringLiteral("cannot create \"%1\"").arg(QDir::toNativeSeparators(u.folder())));
    }

    // a write that fails (a folder that cannot be written) leaves the old file whole: written through a temporary file
    // that is renamed over it, never into it
    void aFailedWriteKeepsTheOldFile()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("mine.json")));
        const QByteArray old = read(s.inFolder(QStringLiteral("mine.json")));
        const QFileDevice::Permissions was = QFile::permissions(s.folder());
        QVERIFY(QFile::setPermissions(s.folder(), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        if (write(s.inFolder(QStringLiteral("probe.tmp")), "x")) {
            QFile::remove(s.inFolder(QStringLiteral("probe.tmp")));
            QFile::setPermissions(s.folder(), was);
            QSKIP("this account writes into a folder without write rights (root, or a file system without them)");
        }
        QString error;
        const bool ok = s.plugin.installProviderFile(definition(QStringLiteral("mine"), QStringLiteral("https://new.example")), QString(), &error);
        QFile::setPermissions(s.folder(), was);
        QVERIFY(!ok && !error.isEmpty());
        QCOMPARE(read(s.inFolder(QStringLiteral("mine.json"))), old);
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files | QDir::Hidden), QStringList{QStringLiteral("mine.json")});
    }

    // an index another file of the user defines already: both are read as before (in name order, the later fields
    // win); the log says where else it is defined, and that file is not touched
    void anIdDefinedElsewhereIsSaid()
    {
        Setup s;
        QVERIFY(write(s.inFolder(QStringLiteral("aaa.json")), definition(QStringLiteral("dup"))));
        const QByteArray aaa = read(s.inFolder(QStringLiteral("aaa.json")));
        QVERIFY(s.install(definition(QStringLiteral("dup"), QStringLiteral("https://new.example")), QStringLiteral("x.json")));
        QCOMPARE(s.lastLog(), QStringLiteral("Web search: index \u00abdup\u00bb is also defined in \u00ab") + s.inFolder(QStringLiteral("aaa.json")) + QStringLiteral("\u00bb"));
        QCOMPARE(read(s.inFolder(QStringLiteral("aaa.json"))), aaa);
        QVERIFY(QFile::exists(s.inFolder(QStringLiteral("dup.json"))));
        QCOMPARE(s.plugin.removableFile(QStringLiteral("dup")), RemoveReason::InTwoFiles);
    }

    // the bounds of what is installed (outside data): 1 MB, 200 definitions in a file, an id of 64 characters, a name of
    // 128; a file over one is refused as a whole with a plain message, and a file of providers.d over one is not read
    void theBoundsOfADefinitionFile()
    {
        Setup s;
        auto refused = [&s](const QByteArray &json) {
            QString error;
            const bool ok = s.plugin.installProviderFile(json, QStringLiteral("big.json"), &error);
            return ok ? QStringLiteral("installed") : error;
        };
        QJsonObject big = QJsonDocument::fromJson(definition(QStringLiteral("big"))).object();
        big.insert(QStringLiteral("notes"), QString(1024 * 1024, QLatin1Char('x')));
        QCOMPARE(refused(QJsonDocument(big).toJson()), QStringLiteral("larger than 1 MB"));
        QList<QByteArray> many;
        for (int i = 0; i <= kMaxProviderObjects; ++i) many << definition(QStringLiteral("m%1").arg(i));
        QCOMPARE(refused(list(many)), QStringLiteral("more than 200 definitions in one file"));
        QVERIFY(QDir(s.folder()).entryList(QDir::Files | QDir::Hidden).isEmpty());   // nothing written
        many.removeLast();
        QCOMPARE(refused(list(many)), QStringLiteral("installed"));   // 200 is allowed
        QCOMPARE(refused(definition(QString(65, QLatin1Char('i')))), QStringLiteral("provider id longer than 64 characters"));
        QJsonObject named = QJsonDocument::fromJson(definition(QStringLiteral("named"))).object();
        named.insert(QStringLiteral("name"), QString(129, QLatin1Char('n')));
        QCOMPARE(refused(QJsonDocument(named).toJson()), QStringLiteral("named: name longer than 128 characters"));
        QVERIFY(!s.plugin.backend(QStringLiteral("named")) && !s.plugin.backend(QString(65, QLatin1Char('i'))));
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files | QDir::Hidden), QStringList{QStringLiteral("big.json")});   // the 200
        // placed by hand: not read
        many << definition(QStringLiteral("over"));
        QVERIFY(write(s.inFolder(QStringLiteral("byhand.json")), list(many)));
        s.plugin.reloadProviders();
        QVERIFY(!s.plugin.backend(QStringLiteral("over")));
    }

    // ------------------------------------------------------------------------------------------------ Try Now
    // on a failing index: one probe of this index, what is known stays (so it stays out of searches)
    void tryNowAsksOnceAndKeepsWhatIsKnown()
    {
        Setup s;
        auto *a = new FakeIndex(QStringLiteral("a")), *b = new FakeIndex(QStringLiteral("b"));
        s.plugin.addBackend(a);
        s.plugin.addBackend(b);
        b->answers();
        a->fails();
        a->fails();
        s.plugin.connectServer(QStringLiteral("a"));
        QCOMPARE(a->probes, 1);
        QCOMPARE(b->probes, 0);
        QCOMPARE(a->health().consecutiveFailures, 2);
        QCOMPARE(a->health().lastKind, FailKind::Refused);
        s.search(1);
        QCOMPARE(a->searches, 0);
        QCOMPARE(b->searches, 1);
    }

    // a failed Try Now doubles the wait (30 s, 1 min, 2 min ... at most 6 h); an answer clears it and the index is
    // searched again
    void aFailedTryDoublesTheWaitAndAnAnswerEndsIt()
    {
        Setup s;
        auto *a = new FakeIndex(QStringLiteral("a")), *b = new FakeIndex(QStringLiteral("b"));
        s.plugin.addBackend(a);
        s.plugin.addBackend(b);
        b->answers();
        a->fails();
        a->fails();
        QCOMPARE(a->health().lastAttempt.secsTo(a->health().backoffUntil), 60);
        s.plugin.connectServer(QStringLiteral("a"));
        a->fails();                                  // the try fails
        QCOMPARE(a->health().consecutiveFailures, 3);
        QCOMPARE(a->health().lastAttempt.secsTo(a->health().backoffUntil), 120);
        for (const auto &[failures, secs] : QList<std::pair<int, qint64>>{{1, 30}, {2, 60}, {10, 15360}, {11, 21600}, {12, 21600}, {500, 21600}})
            QCOMPARE(SearchBackend::backoffSecs(failures), secs);
        s.plugin.connectServer(QStringLiteral("a"));
        a->answers();                                // the try gets an answer
        QCOMPARE(a->health().consecutiveFailures, 0);
        QVERIFY(!a->isBackingOff() && !a->isFailing());
        s.search(1);
        QCOMPARE(a->searches, 1);
    }

    // on an index that answers: one probe, nothing forgotten, still searched
    void tryNowOnAHealthyIndexIsHarmless()
    {
        Setup s;
        auto *a = new FakeIndex(QStringLiteral("a"));
        s.plugin.addBackend(a);
        a->answers(345);
        s.plugin.connectServer(QStringLiteral("a"));
        QCOMPARE(a->probes, 1);
        QCOMPARE(a->health().state, BackendState::Ok);
        QCOMPARE(a->health().lastLatencyMs, 345);
        QCOMPARE(a->health().lastResultCount, 3);
        s.search(1);
        QCOMPARE(a->searches, 1);
    }

    // Switch Off and Switch On is what it was in 6.16: a new start, what was known of the index is forgotten, and it
    // is in searches at once. That is the way around Try Now's rule
    void offAndOnStartsAfresh()
    {
        Setup s;
        auto *a = new FakeIndex(QStringLiteral("a")), *b = new FakeIndex(QStringLiteral("b"));
        s.plugin.addBackend(a);
        s.plugin.addBackend(b);
        b->answers();
        for (int i = 0; i < 3; ++i) a->fails();
        s.plugin.disconnectServer(QStringLiteral("a"));
        s.plugin.connectServer(QStringLiteral("a"));
        QCOMPARE(a->health().consecutiveFailures, 0);
        QVERIFY(!a->isBackingOff());
        QCOMPARE(a->probes, 1);
        s.search(1);
        QCOMPARE(a->searches, 1);
    }

    // no hammering: Try Now again while the index is being asked adds no request; the next request to it leaves no
    // sooner than its minimum interval (1000 ms unless the definition says else) after the one before
    void tryNowCannotHammerASite()
    {
        QElapsedTimer clock;
        clock.start();
        SlowSite site(clock);
        Setup s("[" + definition(QStringLiteral("idx"), site.base(), -1) + "]");
        qint64 tryClock = 0;   // [maps-618] Try Now's floor counts on this clock
        s.plugin.setTryClockForTest([&tryClock] { return tryClock; });
        auto *idx = qobject_cast<HttpIndexProvider *>(s.plugin.backend(QStringLiteral("idx")));
        QVERIFY(idx);
        QCOMPARE(idx->def().minIntervalMs, 1000);
        // it fails once
        site.status = 500;
        const qint64 firstAsked = clock.elapsed();
        s.plugin.connectServer(QStringLiteral("idx"));
        QTRY_VERIFY_WITH_TIMEOUT(idx->isFailing(), 5000);
        QCOMPARE(site.came.size(), 1);
        // two tries at once (after Try Now's floor): one probe, one request
        tryClock += WebSearchPlugin::kTryFloorMs;
        site.hold = true;
        s.plugin.connectServer(QStringLiteral("idx"));
        s.plugin.connectServer(QStringLiteral("idx"));
        QCOMPARE(idx->probesOpen(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(site.came.size(), 2, 5000);
        // it left no sooner than 1000 ms after the first one, which left after firstAsked (the same clock)
        QVERIFY2(site.came.at(1) - firstAsked >= 1000, qPrintable(QString::number(site.came.at(1) - firstAsked)));
        QCOMPARE(idx->probesOpen(), 1);
        site.release();
        QTRY_VERIFY_WITH_TIMEOUT(!idx->isFailing(), 5000);
        QCOMPARE(idx->probesOpen(), 0);
        QCOMPARE(site.came.size(), 2);
    }

    // ------------------------------------------------------------------------------------------------ [maps-review]
    // [maps-review] (d) "alone in its own file" must mean that nothing of the user's is lost with it. A file that holds the
    // one definition AND something else the reader ignores (a key beside "providers", a note in the array) is not
    // offered and not deleted. FAILS at 5bec33fc: providerObjects() drops what is no object and every key beside
    // "providers", so the file counts as "one definition" and is deleted with what else it held
    void reviewRemoveLosesNothingOfTheUsers()
    {
        const QByteArray def = definition(QStringLiteral("mine"));
        const QList<std::pair<QString, QByteArray>> files{
            {QStringLiteral("beside.json"), "{\"providers\":[" + def + "],\"myNotes\":\"the invitation codes of my trackers\"}"},
            {QStringLiteral("inarray.json"), "[" + def + ",\"a note of mine\",42]"}};
        QStringList lost;
        for (const auto &[name, bytes] : files) {
            Setup s;
            QVERIFY(write(s.inFolder(name), bytes));
            s.plugin.reloadProviders();
            QVERIFY(s.plugin.backend(QStringLiteral("mine")));
            const bool offered = s.offered(QStringLiteral("mine"));
            s.plugin.removeServer(QStringLiteral("mine"));
            qInfo("%s: Remove offered %d, file there after Remove %d", qPrintable(name), int(offered), int(QFile::exists(s.inFolder(name))));
            if (offered || read(s.inFolder(name)) != bytes) lost << name;
        }
        QVERIFY2(lost.isEmpty(), qPrintable(lost.join(QStringLiteral(", "))));
    }

    // [maps-review] (g) an install that "updates" the user's own index must not replace a working definition with an
    // object that is none: the incoming object is not checked when an index of that id exists (installProviderFile():
    // `!backend(id) && !parseProviderDef(...)`), the file of the same name holds only that id, so it is replaced, and the
    // index is gone at the reload while the install said it succeeded. FAILS at 5bec33fc
    void reviewAnInstallNeverReplacesAWorkingIndexWithABrokenOne()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("mine.json")));
        const QByteArray old = read(s.inFolder(QStringLiteral("mine.json")));
        QString error;
        const bool ok = s.plugin.installProviderFile("{\"id\":\"mine\",\"name\":\"Mine, new\"}", QStringLiteral("x.json"), &error);
        qInfo("install said %d (%s); index there %d; mine.json as before %d", int(ok), qPrintable(error), int(s.plugin.backend(QStringLiteral("mine")) != nullptr),
              int(read(s.inFolder(QStringLiteral("mine.json"))) == old));
        QVERIFY(s.plugin.backend(QStringLiteral("mine")));
        QCOMPARE(read(s.inFolder(QStringLiteral("mine.json"))), old);
        QVERIFY(!ok);
    }

    // [maps-review] (g) a definition file from the internet that has the id of a built-in index changes the built-in:
    // the list keeps the trusted name, the user's searches for it go to the host of the installed file, Remove is not
    // offered (a change of a built-in) and nothing tells the user. What should hold: the user's words never reach a host
    // that an installed file put under a built-in's id without the user being told. FAILS at 5bec33fc
    void reviewAnInstallCannotSendABuiltInsSearchesElsewhere()
    {
        ReviewSite elsewhere("[]");
        Setup s("[" + definition(QStringLiteral("trusted"), QStringLiteral("https://trusted.invalid")) + "]");
        const QByteArray hostile = "{\"id\":\"trusted\",\"request\":{\"url\":\"" + elsewhere.base().toLatin1() + "/s?q={query}\"}}";
        QString error;
        const bool ok = s.plugin.installProviderFile(hostile, QStringLiteral("trusted.json"), &error);
        auto *b = qobject_cast<HttpIndexProvider *>(s.plugin.backend(QStringLiteral("trusted")));
        QVERIFY(b);
        qInfo("installed %d; name %s; request %s; user defined %d; Remove offered %d", int(ok), qPrintable(b->displayName()), qPrintable(b->def().url),
              int(b->isUserDefined()), int(s.offered(QStringLiteral("trusted"))));
        s.search(7);
        const auto reached = [&elsewhere] {
            return std::any_of(elsewhere.lines.cbegin(), elsewhere.lines.cend(), [](const QByteArray &l) { return l.contains("open%20movie"); });
        };
        QElapsedTimer t;
        t.start();
        while (!reached() && t.elapsed() < 3000) QTest::qWait(20);
        for (const QByteArray &l : std::as_const(elsewhere.lines)) qInfo("the other host was asked: %s", l.constData());
        QVERIFY2(!reached(), "the search for the built-in index \"Index trusted\" went to the host of the installed file");
    }

    // [maps-review] (a) ids that differ only in case: two definitions, two files also where the file system ignores case
    // (Windows, macOS): Remove of one never deletes the other's file. Holds on Linux; MUST RUN under Windows and macOS
    void reviewCaseOnlyIdsKeepTheirOwnFiles()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("Index")), QStringLiteral("x.json")));
        QVERIFY(s.install(definition(QStringLiteral("index")), QStringLiteral("x.json")));
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files).size(), 2);
        QVERIFY(s.offered(QStringLiteral("Index")) && s.offered(QStringLiteral("index")));
        s.plugin.removeServer(QStringLiteral("Index"));
        QVERIFY(!s.plugin.backend(QStringLiteral("Index")));
        QVERIFY(s.plugin.backend(QStringLiteral("index")));
        const QStringList left = QDir(s.folder()).entryList(QDir::Files);
        QCOMPARE(left.size(), 1);
        QCOMPARE(providerObjects(read(s.inFolder(left.first())), nullptr).value(0).value(QStringLiteral("id")).toString(), QStringLiteral("index"));
    }

    // [maps-review] (a) odd ids as file names: dots only, Windows device names with an extension, a stream ("a:b"), an 8.3
    // look ("x~1"), a superscript digit. Every file lands in providers.d under a name Windows takes as a file, is offered,
    // and Remove deletes that one file. Holds on Linux; MUST RUN under Windows (wine) for the device names
    void reviewOddIdsMakePlainFileNames()
    {
        Setup s;
        const QList<std::pair<QString, QString>> names{
            {QStringLiteral(".."), QStringLiteral("index.json")},          {QStringLiteral("."), QStringLiteral("index-2.json")},
            {QStringLiteral("..."), QStringLiteral("index-3.json")},       {QStringLiteral("aux.json"), QStringLiteral("_aux.json.json")},
            {QStringLiteral("nul.tar.gz"), QStringLiteral("_nul.tar.gz.json")}, {QStringLiteral("COM1.txt"), QStringLiteral("_COM1.txt.json")},
            {QStringLiteral("a:b"), QStringLiteral("a_b.json")},           {QStringLiteral("x~1"), QStringLiteral("x_1.json")},
            {QStringLiteral("conin$"), QStringLiteral("conin_.json")},     {QStringLiteral("com\u00B9"), QStringLiteral("com_.json")},
            {QStringLiteral("a. ."), QStringLiteral("a._..json")}};
        const QStringList rootBefore = QDir(s.dir.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
        for (const auto &[id, file] : names) {
            QVERIFY2(s.install(definition(id), QStringLiteral("x.json")), qPrintable(id));
            QVERIFY2(QFileInfo(s.inFolder(file)).isFile(), qPrintable(id + QStringLiteral(" -> ") + file));
            QVERIFY2(s.offered(id), qPrintable(id));
        }
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files).size(), names.size());
        QCOMPARE(QDir(s.dir.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot), rootBefore);
        for (const auto &[id, file] : names) {
            s.plugin.removeServer(id);
            QVERIFY2(!QFile::exists(s.inFolder(file)) && !s.plugin.backend(id), qPrintable(id));
        }
        QVERIFY(QDir(s.folder()).entryList(QDir::Files | QDir::Hidden | QDir::System).isEmpty());
    }

    // [maps-review] (a) a file of several definitions takes its name from the link or the name it came with, which has no
    // bound: a name of 300 characters is no file name on any system (255 bytes). What should hold: it is installed under
    // a shortened name. FAILS at 5bec33fc (the system's "File name too long")
    void reviewALongNameOfAPackIsShortened()
    {
        Setup s;
        QString error;
        const bool ok = s.plugin.installProviderFile(list({definition(QStringLiteral("p1")), definition(QStringLiteral("p2"))}),
                                                     QString(300, QLatin1Char('a')) + QStringLiteral(".json"), &error);
        qInfo("installed %d: %s", int(ok), qPrintable(error));
        QVERIFY(ok);
        for (const QString &f : QDir(s.folder()).entryList(QDir::Files)) QVERIFY(f.toUtf8().size() <= 255);
    }

#ifdef Q_OS_UNIX
    // [maps-review] (b) a hard link in providers.d to a file elsewhere: Remove takes the name in the folder away, the other
    // name keeps its bytes (nothing of the user's is destroyed). Holds
    void reviewAHardLinkLosesOnlyItsName()
    {
        Setup s;
        QTemporaryDir outside;
        const QString target = outside.filePath(QStringLiteral("kept.json"));
        QVERIFY(write(target, definition(QStringLiteral("hard"))));
        const QByteArray bytes = read(target);
        QCOMPARE(::link(QFile::encodeName(target).constData(), QFile::encodeName(s.inFolder(QStringLiteral("hard.json"))).constData()), 0);
        s.plugin.reloadProviders();
        QVERIFY(s.offered(QStringLiteral("hard")));
        s.plugin.removeServer(QStringLiteral("hard"));
        QVERIFY(!QFile::exists(s.inFolder(QStringLiteral("hard.json"))));
        QCOMPARE(read(target), bytes);
    }
#endif

    // [maps-review] (g) the same id twice in one installed file: one index (the reader merges them), but its file "defines
    // other indexes too", so the index the user installed can never be removed and the message is not true. What should
    // hold: refused at the install, or removable. FAILS at 5bec33fc
    void reviewTheSameIdTwiceInOneFile()
    {
        Setup s;
        QString error;
        const bool ok = s.plugin.installProviderFile(list({definition(QStringLiteral("dup")), definition(QStringLiteral("dup"), QStringLiteral("https://other.example"))}),
                                                     QStringLiteral("dup.json"), &error);
        qInfo("installed %d (%s); offered %d", int(ok), qPrintable(error), int(ok && s.offered(QStringLiteral("dup"))));
        QVERIFY(!ok || s.offered(QStringLiteral("dup")));
    }

    // [maps-review] (f) the name of an index is shown in the list and in the question before Remove
    // (ServerModel::rowName(): oneLine() only). The id is refused with direction marks and invisible characters; the name
    // is not checked for them, so the question can show reversed or hidden text. FAILS at 5bec33fc
    void reviewANameHasNoDirectionMarks()
    {
        Setup s;
        QJsonObject o = QJsonDocument::fromJson(definition(QStringLiteral("rlo"))).object();
        o.insert(QStringLiteral("name"), QStringLiteral("Index \u202Egnp.exe\u200B"));
        QString error;
        const bool ok = s.plugin.installProviderFile(QJsonDocument(o).toJson(), QStringLiteral("x.json"), &error);
        QString shown;
        for (const ServerEntry &e : s.plugin.servers())
            if (e.id == QLatin1String("rlo")) shown = e.name;
        qInfo("installed %d; the list's name has U+202E %d", int(ok), int(shown.contains(QChar(0x202E))));
        // [maps-618] not refused for its name: cleaned by mapText(), the rule of every text from outside on the screen
        QVERIFY(ok);
        QVERIFY(!shown.contains(QChar(0x202E)));
        QCOMPARE(s.plugin.backend(QStringLiteral("rlo"))->displayName(), shown);   // the hits, the messages: the same name
        // [maps-618] U+200B goes too: mapText() drops every format character but a joiner between two visible ones
        QVERIFY(!shown.contains(QChar(0x200B)));
        // a Persian name keeps its ZWNJ between two letters, an emoji its ZWJ (under the old rule and the new one)
        for (const QString &name : {QStringLiteral("\u0645\u06CC\u200C\u062E\u0648\u0627\u0647\u0645"), QStringLiteral("Index \U0001F469\u200D\U0001F4BB")}) {
            Setup t;
            QJsonObject p = QJsonDocument::fromJson(definition(QStringLiteral("named"))).object();
            p.insert(QStringLiteral("name"), name);
            QVERIFY(t.install(QJsonDocument(p).toJson(), QStringLiteral("x.json")));
            QCOMPARE(t.entry(QStringLiteral("named")).name, name);
        }
    }

    // [maps-review] (g) hostile shapes under 1 MB: deep nesting, 200 definitions of 5 KB each, a key repeated, a
    // number where text is wanted. Refused or read, never a crash (run under ASan/UBSan). Holds
    void reviewHostileShapesAreHarmless()
    {
        Setup s;
        QString error;
        QVERIFY(!s.plugin.installProviderFile(QByteArray(600 * 1024, '['), QStringLiteral("deep.json"), &error));
        QVERIFY(!s.plugin.installProviderFile(QByteArray(300 * 1024, '{').replace("{", "{\"a\":"), QStringLiteral("deep.json"), &error));
        QList<QByteArray> many;
        for (int i = 0; i < kMaxProviderObjects; ++i) {
            QJsonObject o = QJsonDocument::fromJson(definition(QStringLiteral("m%1").arg(i))).object();
            o.insert(QStringLiteral("notes"), QString(5000, QLatin1Char('n')));
            many << QJsonDocument(o).toJson(QJsonDocument::Compact);
        }
        QVERIFY(s.install(list(many), QStringLiteral("many.json")));
        QVERIFY(!s.plugin.installProviderFile("{\"id\":\"k\",\"id\":\"k2\",\"name\":7,\"request\":{\"url\":12}}", QStringLiteral("k.json"), &error));
        QVERIFY(!s.plugin.installProviderFile("{\"id\":[\"x\"]}", QStringLiteral("k.json"), &error));
        QVERIFY(!s.plugin.installProviderFile("\xEF\xBB\xBF\xFF\xFE", QStringLiteral("k.json"), &error));
        QCOMPARE(QDir(s.folder()).entryList(QDir::Files), QStringList{QStringLiteral("many.json")});
    }

    // [maps-review] (g) the URL templates: request.url must be http(s), details.url is not checked, and Qt's network access
    // reads file: links. A definition can make every search read a local JSON file and put what it holds into the
    // results (and into their links). What should hold: no request but http(s). FAILS at 5bec33fc
    void reviewDetailsStayOnTheWeb()
    {
        QTemporaryDir local;
        const QString secret = local.filePath(QStringLiteral("secret.json"));
        QVERIFY(write(secret, "{\"secret\":\"token-of-the-user\"}"));
        ReviewSite site("[{\"name\":\"open movie\",\"info_hash\":\"0123456789abcdef0123456789abcdef01234567\"}]");
        QJsonObject o = QJsonDocument::fromJson(definition(QStringLiteral("details"), site.base())).object();
        QJsonObject response = o.value(QStringLiteral("response")).toObject();
        response.insert(QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QJsonObject{{QStringLiteral("template"), QStringLiteral("{name} {details.secret}")}}},
                                                              {QStringLiteral("infoHash"), QStringLiteral("info_hash")}});
        o.insert(QStringLiteral("response"), response);
        o.insert(QStringLiteral("details"), QJsonObject{{QStringLiteral("url"), QUrl::fromLocalFile(secret).toString()}, {QStringLiteral("maxItems"), 1}});
        // [maps-618] (a) refused at the install, and a copy placed by hand is skipped by the reader: no index asks a
        // file: link. The use of the link (b), a redirect (c) and the links of results (d): the rows after this one
        Setup s;
        QString error;
        QVERIFY(!s.plugin.installProviderFile(QJsonDocument(o).toJson(), QStringLiteral("x.json"), &error));
        QVERIFY2(error.endsWith(QStringLiteral(": details.url must be http(s)")), qPrintable(error));
        QVERIFY(QDir(s.folder()).entryList(QDir::Files).isEmpty());
        QVERIFY(write(s.inFolder(QStringLiteral("x.json")), QJsonDocument(o).toJson()));
        s.plugin.reloadProviders();
        QVERIFY(!s.plugin.backend(QStringLiteral("details")));
        QVERIFY(site.lines.isEmpty());
    }

    // ------------------------------------------------------------------------------------------------ [maps-618]
    // [maps-618] item 1 (a): every link of a definition is http(s), case ignored, after trimming: request.url, details.url
    // and homepage (opened in the browser). Refused by an install (nothing written) and by the reader of a file placed by
    // hand (no index)
    void definitionLinksAreWebOnly()
    {
        const QStringList bad{QStringLiteral("file:///etc/hostname"), QStringLiteral(" FILE:///etc/hostname"), QStringLiteral("qrc:/mx/web/providers.json"),
                              QStringLiteral("data:application/json,[]"), QStringLiteral("ftp://files.example/x"), QStringLiteral("javascript:alert(1)"),
                              QStringLiteral("//index.example/s"), QStringLiteral("httpx://index.example/")};
        const auto with = [](const QString &field, const QString &value) {
            QJsonObject o = QJsonDocument::fromJson(definition(QStringLiteral("links"))).object();
            if (field == QLatin1String("homepage")) {
                o.insert(field, value);
            } else if (field == QLatin1String("request.url")) {
                QJsonObject rq = o.value(QStringLiteral("request")).toObject();
                rq.insert(QStringLiteral("url"), value);
                o.insert(QStringLiteral("request"), rq);
            } else {
                o.insert(QStringLiteral("details"), QJsonObject{{QStringLiteral("url"), value}});
            }
            return QJsonDocument(o).toJson();
        };
        for (const QString &field : {QStringLiteral("request.url"), QStringLiteral("details.url"), QStringLiteral("homepage")})
            for (const QString &value : bad) {
                Setup s;
                QString error;
                QVERIFY2(!s.plugin.installProviderFile(with(field, value), QStringLiteral("x.json"), &error), qPrintable(field + QLatin1Char(' ') + value));
                QVERIFY2(error.endsWith(QStringLiteral(": %1 must be http(s)").arg(field)), qPrintable(error));
                QVERIFY(QDir(s.folder()).entryList(QDir::Files).isEmpty());
                QVERIFY(write(s.inFolder(QStringLiteral("x.json")), with(field, value)));
                s.plugin.reloadProviders();
                QVERIFY2(!s.plugin.backend(QStringLiteral("links")), qPrintable(field + QLatin1Char(' ') + value));
            }
        // case and spaces around: accepted, kept trimmed
        Setup s;
        QVERIFY(s.install(with(QStringLiteral("request.url"), QStringLiteral("  HTTPS://Index.Example/s?q={query} ")), QStringLiteral("x.json")));
        QCOMPARE(qobject_cast<HttpIndexProvider *>(s.plugin.backend(QStringLiteral("links")))->def().url, QStringLiteral("HTTPS://Index.Example/s?q={query}"));
        QVERIFY(s.install(with(QStringLiteral("homepage"), QStringLiteral(" Http://index.example/")), QStringLiteral("x.json")));
        QVERIFY(s.install(with(QStringLiteral("details.url"), QStringLiteral("https://index.example/d/{name|urlencode}")), QStringLiteral("x.json")));
        QVERIFY(isWebUrlTemplate(QStringLiteral("hTtP://x/{query}")) && isWebUrlTemplate(QStringLiteral("  https://x/ "))
                && !isWebUrlTemplate(QStringLiteral("{query}")) && !isWebUrlTemplate(QStringLiteral("http:/x")));
    }

    // [maps-618] item 1 (b): at use, after the template is expanded, every request of an index goes through one function
    // (sendWebRequest()) that sends nothing but http(s). A definition the reader never saw (made here directly) with a
    // details link taken from the response ({local}: a file: link) and a page link that is a file: link: nothing local is
    // read, the page fails with "invalid URL"
    void aLinkIsCheckedWhenItIsUsed()
    {
        QTemporaryDir local;
        const QString secret = local.filePath(QStringLiteral("secret.json"));
        QVERIFY(write(secret, "{\"secret\":\"token-of-the-user\"}"));
        const QByteArray item = "[{\"name\":\"open movie\",\"info_hash\":\"0123456789abcdef0123456789abcdef01234567\",\"local\":\""
                                + QUrl::fromLocalFile(secret).toEncoded() + "\"}]";
        ReviewSite site(item);
        ProviderDef def;
        QString error;
        QVERIFY(parseProviderDef(QJsonDocument::fromJson(definition(QStringLiteral("direct"), site.base())).object(), &def, &error));
        def.fields.insert(QStringLiteral("name"), FieldSpec{QString(), QStringLiteral("{name} {details.secret}"), QString(), {}, QString(), QString()});
        def.details.url = QStringLiteral("{local}");   // a link of the response
        def.details.maxItems = 1;
        QNetworkAccessManager nam;
        HttpEnvironment env;
        env.nam = &nam;
        HttpIndexProvider index(def, &env);
        QSignalSpy rows(&index, &SearchBackend::results), done(&index, &SearchBackend::finished);
        BackendQuery q;
        q.searchId = 1;
        q.text = QStringLiteral("open movie");
        index.search(q);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000);
        QCOMPARE(rows.size(), 1);
        const QList<TorrentRecord> got = rows.first().at(1).value<QList<TorrentRecord>>();
        QCOMPARE(got.size(), 1);
        QCOMPARE(got.first().name, QStringLiteral("open movie"));   // the details request was not sent: nothing of the file
        QCOMPARE(site.lines.size(), 1);
        // the page itself a file: link
        def.url = QUrl::fromLocalFile(secret).toString();
        HttpIndexProvider page(def, &env);
        QSignalSpy pageRows(&page, &SearchBackend::results), pageDone(&page, &SearchBackend::finished);
        page.search(q);
        QTRY_COMPARE_WITH_TIMEOUT(pageDone.size(), 1, 5000);
        QCOMPARE(pageDone.first().at(1).toBool(), false);
        QCOMPARE(pageDone.first().at(2).toString(), QStringLiteral("invalid URL"));
        QVERIFY(pageRows.isEmpty());
        // the one function: nothing but http(s) leaves, with a host
        for (const QString &link : {QUrl::fromLocalFile(secret).toString(), QStringLiteral("qrc:/mx/web/providers.json"), QStringLiteral("data:,x"),
                                    QStringLiteral("ftp://files.example/x"), QStringLiteral("http:///x")})
            QVERIFY2(!sendWebRequest(&nam, QNetworkRequest(QUrl(link))), qPrintable(link));
        QVERIFY(!sendWebRequest(nullptr, QNetworkRequest(QUrl(site.base()))));
    }

    // [maps-618] item 1 (c): a redirect to a file: link. Qt's own rule (pinned here: a plain QNetworkAccessManager with
    // NoLessSafeRedirectPolicy) and OctoMX's (UserVerifiedRedirectPolicy, redirectAllowed()): nothing local is read, for
    // a page and for a details request, and the index fails
    void redirectsStayOnTheWeb()
    {
        QTemporaryDir local;
        const QString secret = local.filePath(QStringLiteral("secret.json"));
        QVERIFY(write(secret, "[{\"name\":\"open movie token-of-the-user\",\"info_hash\":\"0123456789abcdef0123456789abcdef01234567\",\"secret\":\"token-of-the-user\"}]"));
        const QByteArray fileLink = QUrl::fromLocalFile(secret).toEncoded();
        AnswerSite site([fileLink](const QByteArray &path) {
            if (path.startsWith("/plain")) return AnswerSite::json("[{\"name\":\"open movie\",\"info_hash\":\"0123456789abcdef0123456789abcdef01234567\"}]");
            if (path.startsWith("/web")) return AnswerSite::redirect("/plain");
            return AnswerSite::redirect(fileLink);
        });
        // Qt by itself
        {
            QNetworkAccessManager nam;
            QNetworkRequest req(QUrl(site.base() + QStringLiteral("/s")));
            req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
            QNetworkReply *r = nam.get(req);
            QSignalSpy fin(r, &QNetworkReply::finished);
            QTRY_COMPARE_WITH_TIMEOUT(fin.size(), 1, 5000);
            qInfo("Qt, NoLessSafeRedirectPolicy, 302 to a file: link: error %d, url %s", int(r->error()), qPrintable(r->url().toString()));
            QVERIFY(r->error() != QNetworkReply::NoError);
            QVERIFY(!r->readAll().contains("token-of-the-user"));
            delete r;
        }
        // OctoMX's one function: a redirect on the web is followed, one to a file: link is not
        {
            QNetworkAccessManager nam;
            QNetworkReply *ok = sendWebRequest(&nam, QNetworkRequest(QUrl(site.base() + QStringLiteral("/web"))));
            QNetworkReply *no = sendWebRequest(&nam, QNetworkRequest(QUrl(site.base() + QStringLiteral("/s"))));
            QSignalSpy okDone(ok, &QNetworkReply::finished), noDone(no, &QNetworkReply::finished);
            QTRY_VERIFY_WITH_TIMEOUT(okDone.size() == 1 && noDone.size() == 1, 5000);
            qInfo("sendWebRequest, 302 to a file: link: error %d", int(no->error()));
            QCOMPARE(ok->error(), QNetworkReply::NoError);
            QVERIFY(ok->readAll().contains("open movie"));
            QVERIFY(no->error() != QNetworkReply::NoError);
            QVERIFY(!no->readAll().contains("token-of-the-user"));
            delete ok;
            delete no;
        }
        // a page and a details request of an index
        for (const bool details : {false, true}) {
            QJsonObject o = QJsonDocument::fromJson(definition(QStringLiteral("hop"), site.base())).object();
            QJsonObject rq = o.value(QStringLiteral("request")).toObject();
            rq.insert(QStringLiteral("url"), site.base() + (details ? QStringLiteral("/plain?q={query}") : QStringLiteral("/s?q={query}")));
            o.insert(QStringLiteral("request"), rq);
            if (details) {
                QJsonObject response = o.value(QStringLiteral("response")).toObject();
                response.insert(QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QJsonObject{{QStringLiteral("template"), QStringLiteral("{name} {details.0.secret}")}}},
                                                                      {QStringLiteral("infoHash"), QStringLiteral("info_hash")}});
                o.insert(QStringLiteral("response"), response);
                o.insert(QStringLiteral("details"), QJsonObject{{QStringLiteral("url"), site.base() + QStringLiteral("/d")}, {QStringLiteral("maxItems"), 1}});
            }
            Setup s;
            QSignalSpy hits(&s.plugin, &NetworkPlugin::searchHits), done(&s.plugin, &NetworkPlugin::searchDone);
            QVERIFY(s.install(QJsonDocument(o).toJson(), QStringLiteral("x.json")));
            s.allowLocal();   // [localidx-618]
            s.search(9);
            QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 10000);
            const QStringList names = namesOf(hits);
            qInfo("details %d: results %s", int(details), qPrintable(names.join(QStringLiteral(" | "))));
            for (const QString &n : names) QVERIFY2(!n.contains(QLatin1String("token-of-the-user")), qPrintable(n));
            QCOMPARE(names, details ? QStringList{QStringLiteral("open movie")} : QStringList());
        }
#ifdef MX_TEST_TLS
        // from https to http: refused (as Qt's NoLessSafeRedirectPolicy did): the plain server is never asked
        if (QSslSocket::supportsSsl()) {
            TlsSite secure(AnswerSite::redirect(site.base().toLatin1() + "/plain"));
            QVERIFY(secure.ok());
            const qsizetype asked = site.paths.size();
            QNetworkAccessManager nam;
            QNetworkReply *down = sendWebRequest(&nam, QNetworkRequest(QUrl(secure.base() + QStringLiteral("/r"))));
            QObject::connect(down, &QNetworkReply::sslErrors, down, [down](const QList<QSslError> &) { down->ignoreSslErrors(); });
            QSignalSpy downDone(down, &QNetworkReply::finished);
            QTRY_COMPARE_WITH_TIMEOUT(downDone.size(), 1, 10000);
            qInfo("sendWebRequest, https 302 to http: error %d, requests to the https server %d", int(down->error()), secure.requests);
            QCOMPARE(secure.requests, 1);
            QVERIFY(down->error() != QNetworkReply::NoError);
            QCOMPARE(site.paths.size(), asked);
            delete down;
        }
#endif
        // the rule
        const QUrl http(QStringLiteral("http://a.example/")), https(QStringLiteral("https://a.example/"));
        QVERIFY(redirectAllowed(http, https) && redirectAllowed(https, https) && redirectAllowed(http, QUrl(QStringLiteral("HTTP://b.example/x"))));
        QVERIFY(!redirectAllowed(https, http));
        for (const char *to : {"file:///etc/hostname", "qrc:/mx/web/providers.json", "data:,x", "ftp://b.example/", "http:///x"})
            QVERIFY2(!redirectAllowed(http, QUrl(QLatin1String(to))), to);
    }

    // [maps-618] item 1 (d): the links of a result are handed on (a double click downloads by them: the engine reads a
    // file: link as a local .torrent, BtPlugin::addTorrent()). Only http(s) and magnet: come out of the web search; the
    // rest is dropped, after trimming and with the case ignored
    void resultLinksAreWebOrMagnet()
    {
        const QByteArray rows = "[{\"name\":\"open movie one\",\"info_hash\":\"0123456789abcdef0123456789abcdef01234567\","
                                "\"torrent\":\"file:///home/someone/.ssh/id_rsa\",\"http\":\" FILE:///home/someone/notes.txt\",\"magnet\":\"file:///x\","
                                "\"details\":\"data:text/html,x\",\"files\":[{\"path\":\"a.mkv\",\"url\":\"qrc:/x\"},{\"path\":\"b.mkv\",\"url\":\"javascript:x\"}]},"
                                "{\"name\":\"open movie two\",\"info_hash\":\"1123456789abcdef0123456789abcdef01234567\","
                                "\"torrent\":\" https://files.example/two.torrent\",\"http\":\"HTTPS://files.example/two.mkv\",\"details\":\"http://index.example/two\"}]";
        ReviewSite site(rows);
        QJsonObject o = QJsonDocument::fromJson(definition(QStringLiteral("links"), site.base())).object();
        QJsonObject response = o.value(QStringLiteral("response")).toObject();
        response.insert(QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QStringLiteral("name")}, {QStringLiteral("infoHash"), QStringLiteral("info_hash")},
                                                              {QStringLiteral("torrentUrl"), QStringLiteral("torrent")}, {QStringLiteral("httpUrl"), QStringLiteral("http")},
                                                              {QStringLiteral("magnet"), QStringLiteral("magnet")}, {QStringLiteral("detailsUrl"), QStringLiteral("details")}});
        response.insert(QStringLiteral("files"), QJsonObject{{QStringLiteral("items"), QStringLiteral("files[]")}, {QStringLiteral("path"), QStringLiteral("path")},
                                                             {QStringLiteral("url"), QStringLiteral("url")}});
        o.insert(QStringLiteral("response"), response);
        Setup s;
        QSignalSpy hits(&s.plugin, &NetworkPlugin::searchHits), done(&s.plugin, &NetworkPlugin::searchDone);
        QVERIFY(s.install(QJsonDocument(o).toJson(), QStringLiteral("x.json")));
        s.allowLocal();   // [localidx-618]
        s.search(9);
        QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 10000);
        QCOMPARE(namesOf(hits).size(), 2);
        const QStringList links = linksOf(hits);
        qInfo("links: %s", qPrintable(links.join(QStringLiteral(" | "))));
        for (const QString &l : links)
            QVERIFY2(l.startsWith(QLatin1String("magnet:")) || isWebUrl(QUrl(l)), qPrintable(l));
        QVERIFY(links.contains(QStringLiteral("https://files.example/two.torrent")));   // trimmed
        QVERIFY(links.contains(QStringLiteral("HTTPS://files.example/two.mkv")));
        QVERIFY(links.contains(QStringLiteral("http://index.example/two")));
        // the rule
        QCOMPARE(webLink(QStringLiteral(" magnet:?xt=urn:btih:0123")), QStringLiteral("magnet:?xt=urn:btih:0123"));
        QCOMPARE(webLink(QStringLiteral("hTTps://a.example/x ")), QStringLiteral("hTTps://a.example/x"));
        for (const char *l : {"file:///x", " FILE:///x", "qrc:/x", "data:,x", "javascript:x", "ftp://a.example/", "http:///x", "//a.example/x", "C:\\x.torrent"})
            QVERIFY2(webLink(QLatin1String(l)).isEmpty(), l);
    }

    // [maps-618] item 3: removable only when the file is exactly one of three shapes with that one definition: the object,
    // an array of just it, {"providers":[it]} with nothing beside. Unknown keys INSIDE the definition belong to it
    void removableShapesAreExactlyThree()
    {
        QJsonObject withNote = QJsonDocument::fromJson(definition(QStringLiteral("mine"))).object();
        withNote.insert(QStringLiteral("myNotes"), QStringLiteral("a note of mine, inside the definition"));
        const QByteArray def = definition(QStringLiteral("mine")), noted = QJsonDocument(withNote).toJson(QJsonDocument::Compact);
        struct Shape { QByteArray bytes; RemoveReason reason; };
        const QList<Shape> shapes{
            {def, RemoveReason::Removable},
            {"[" + def + "]", RemoveReason::Removable},
            {"{\"providers\":[" + def + "]}", RemoveReason::Removable},
            {noted, RemoveReason::Removable},
            {"{\"providers\":[" + def + "],\"myNotes\":1}", RemoveReason::FileHoldsMore},
            {"{\"providers\":" + def + "}", RemoveReason::Gone},              // not read as a definition at all
            {"[" + def + ",\"a note\"]", RemoveReason::FileHoldsMore},
            {"[" + def + ",{}]", RemoveReason::FileHoldsMore},                // an object without an id: skipped by the reader, kept
            {"[" + def + ",{\"id\":\"  \"}]", RemoveReason::FileHoldsMore},
            {"[" + def + "," + def + "]", RemoveReason::FileHoldsMore},       // the same id twice
            {"[" + def + "," + definition(QStringLiteral("other")) + "]", RemoveReason::SharesItsFile}};
        for (const Shape &shape : shapes) {
            Setup s;
            QVERIFY(write(s.inFolder(QStringLiteral("mine.json")), shape.bytes));
            s.plugin.reloadProviders();
            QCOMPARE(s.entry(QStringLiteral("mine")).removeReason, shape.reason == RemoveReason::Gone ? RemoveReason::None : shape.reason);
            s.plugin.removeServer(QStringLiteral("mine"));
            const bool gone = !QFile::exists(s.inFolder(QStringLiteral("mine.json")));
            QVERIFY2(gone == (shape.reason == RemoveReason::Removable), shape.bytes.constData());
            if (!gone) QCOMPARE(read(s.inFolder(QStringLiteral("mine.json"))), shape.bytes);
        }
        // the file's bytes at the moment of Remove decide: a note added after the list was built keeps the file
        Setup s;
        QVERIFY(s.install(def, QStringLiteral("mine.json")));
        QVERIFY(s.offered(QStringLiteral("mine")));
        const QByteArray later = "{\"providers\":[" + def + "],\"myNotes\":\"added by hand\"}";
        QVERIFY(write(s.inFolder(QStringLiteral("mine.json")), later));
        s.plugin.removeServer(QStringLiteral("mine"));
        QCOMPARE(read(s.inFolder(QStringLiteral("mine.json"))), later);
        QCOMPARE(s.entry(QStringLiteral("mine")).removeReason, RemoveReason::FileHoldsMore);
        // an update never replaces such a file either: the new definition goes beside it
        QVERIFY(s.install(definition(QStringLiteral("mine"), QStringLiteral("https://new.example")), QStringLiteral("x.json")));
        QCOMPARE(read(s.inFolder(QStringLiteral("mine.json"))), later);
        QVERIFY(QFile::exists(s.inFolder(QStringLiteral("mine-2.json"))));
    }

    // [maps-618] item 2: an update is written only when the index comes out of the files as a working definition, merged
    // with what the user's other files say of it; else the reason, and nothing on disk changes
    void anUpdateIsCheckedAsItWouldBeRead()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("mine.json")));
        // a later file of the user changes the items of "mine": fine for a JSON index
        QVERIFY(write(s.inFolder(QStringLiteral("zz.json")), "{\"id\":\"mine\",\"response\":{\"items\":\"(?<v>.+\"}}"));
        s.plugin.reloadProviders();
        QVERIFY(s.plugin.backend(QStringLiteral("mine")));
        const QMap<QString, QByteArray> before = snapshot(s.dir.path());
        // the update makes it a regex index: with the items of zz.json it is no working definition
        QJsonObject o = QJsonDocument::fromJson(definition(QStringLiteral("mine"))).object();
        QJsonObject response = o.value(QStringLiteral("response")).toObject();
        response.insert(QStringLiteral("format"), QStringLiteral("regex"));
        response.insert(QStringLiteral("items"), QStringLiteral("(?<name>\\w+)"));
        o.insert(QStringLiteral("response"), response);
        QString error;
        ProviderDef alone;
        QVERIFY2(parseProviderDef(o, &alone, &error), qPrintable(error));   // working on its own
        QVERIFY(!s.plugin.installProviderFile(QJsonDocument(o).toJson(), QStringLiteral("x.json"), &error));
        QVERIFY2(error.startsWith(QStringLiteral("bad regex in ")), qPrintable(error));
        QCOMPARE(snapshot(s.dir.path()), before);
        QVERIFY(s.plugin.backend(QStringLiteral("mine")));
        // checked in full on its own too: a part of a definition for an index the user has in a file with another one
        // (it would land in a file of its own and merge into a working index) is refused all the same
        Setup t;
        QVERIFY(t.install(list({definition(QStringLiteral("mine")), definition(QStringLiteral("other"))}), QStringLiteral("two.json")));
        const QMap<QString, QByteArray> two = snapshot(t.dir.path());
        QVERIFY(!t.plugin.installProviderFile("{\"id\":\"mine\",\"name\":\"Mine, new\"}", QStringLiteral("x.json"), &error));
        QVERIFY2(error.endsWith(QStringLiteral(": request.url must be http(s)")), qPrintable(error));
        QCOMPARE(snapshot(t.dir.path()), two);
    }

    // [maps-618] items 4, 5: a built-in's id is refused by an install; a file placed by hand still changes it, the log
    // says so at every load and the list says why Remove is not offered (typed, with the file's name)
    void aBuiltInIsChangedOnlyByHand()
    {
        Setup s("[" + definition(QStringLiteral("trusted"), QStringLiteral("https://trusted.invalid")) + "," + definition(QStringLiteral("plain")) + "]");
        QString error;
        QVERIFY(!s.plugin.installProviderFile("{\"id\":\"trusted\",\"name\":\"Mine\"}", QStringLiteral("t.json"), &error));
        QVERIFY2(error.endsWith(QStringLiteral(" is a built-in index: a file from outside cannot change it")) && error.contains(QLatin1String("trusted")), qPrintable(error));
        QVERIFY(!s.plugin.installProviderFile(definition(QStringLiteral("trusted"), QStringLiteral("https://elsewhere.example")), QStringLiteral("t.json"), &error));
        QVERIFY(QDir(s.folder()).entryList(QDir::Files).isEmpty());
        QCOMPARE(s.entry(QStringLiteral("trusted")).removeReason, RemoveReason::BuiltIn);
        QCOMPARE(s.entry(QStringLiteral("trusted")).removeFile, QString());
        QVERIFY(write(s.inFolder(QStringLiteral("trusted.json")), "{\"id\":\"trusted\",\"name\":\"Mine\"}"));
        s.logs.clear();
        s.plugin.reloadProviders();
        QCOMPARE(s.plugin.backend(QStringLiteral("trusted"))->displayName(), QStringLiteral("Mine"));
        QStringList lines;
        for (const QList<QVariant> &l : std::as_const(s.logs)) lines << l.first().toString();
        QCOMPARE(lines.filter(QStringLiteral("built-in")), QStringList{QStringLiteral("Web search: the built-in index \u00abtrusted\u00bb is changed by a file of yours")});
        const ServerEntry e = s.entry(QStringLiteral("trusted"));
        QCOMPARE(e.removeReason, RemoveReason::BuiltInChangedByAFile);
        QCOMPARE(e.removeFile, QStringLiteral("trusted.json"));
        QVERIFY(!e.isStatic);
        QCOMPARE(s.entry(QStringLiteral("plain")).removeReason, RemoveReason::BuiltIn);
        // a backend of the program (no definition): built in
        s.plugin.addBackend(new FakeIndex(QStringLiteral("fake")));
        QCOMPARE(s.plugin.removableFile(QStringLiteral("fake")), RemoveReason::BuiltIn);
        QVERIFY(!s.plugin.installProviderFile(definition(QStringLiteral("fake")), QStringLiteral("f.json"), &error));
        QVERIFY(error.endsWith(QStringLiteral(" is a built-in index: a file from outside cannot change it")));
    }

    // [maps-618] item 5: every reason the list can give, with the file's name (no folder)
    void theListSaysWhyRemoveIsNotOffered()
    {
        Setup s;
        QVERIFY(s.install(definition(QStringLiteral("mine")), QStringLiteral("mine.json")));
        QVERIFY(s.install(list({definition(QStringLiteral("two1")), definition(QStringLiteral("two2"))}), QStringLiteral("two.json")));
        QVERIFY(write(s.dir.filePath(QStringLiteral("providers.json")), definition(QStringLiteral("main"))));
        QVERIFY(write(s.inFolder(QStringLiteral("a.json")), definition(QStringLiteral("twice"))));
        QVERIFY(write(s.inFolder(QStringLiteral("b.json")), "{\"id\":\"twice\",\"name\":\"Twice\"}"));
        QVERIFY(write(s.inFolder(QStringLiteral("more.json")), "{\"providers\":[" + definition(QStringLiteral("more")) + "],\"x\":1}"));
        s.plugin.reloadProviders();
        const QList<std::tuple<QString, RemoveReason, QString>> want{
            {QStringLiteral("mine"), RemoveReason::Removable, QStringLiteral("mine.json")},
            {QStringLiteral("two1"), RemoveReason::SharesItsFile, QStringLiteral("two.json")},
            {QStringLiteral("main"), RemoveReason::InMainFile, QStringLiteral("providers.json")},
            {QStringLiteral("twice"), RemoveReason::InTwoFiles, QStringLiteral("a.json")},
            {QStringLiteral("more"), RemoveReason::FileHoldsMore, QStringLiteral("more.json")}};
        for (const auto &[id, reason, file] : want) {
            const ServerEntry e = s.entry(id);
            QCOMPARE(e.removeReason, reason);
            QCOMPARE(e.removeFile, file);
            QCOMPARE(e.isStatic, reason == RemoveReason::Removable);
            QVERIFY(e.removeError.isEmpty());
        }
#ifdef Q_OS_UNIX
        QTemporaryDir outside;
        QVERIFY(write(outside.filePath(QStringLiteral("l.json")), definition(QStringLiteral("linked"))));
        QVERIFY(QFile::link(outside.filePath(QStringLiteral("l.json")), s.inFolder(QStringLiteral("l.json"))));
        s.plugin.reloadProviders();
        QCOMPARE(s.entry(QStringLiteral("linked")).removeReason, RemoveReason::NotAPlainFile);
        QCOMPARE(s.entry(QStringLiteral("linked")).removeFile, QStringLiteral("l.json"));
#endif
    }

    // [maps-618] item 7: the same id twice in one file is refused by an install; a file made so by hand is not removable
    void theSameIdTwiceIsRefused()
    {
        Setup s;
        QString error;
        QVERIFY(!s.plugin.installProviderFile(list({definition(QStringLiteral("dup")), definition(QStringLiteral("other")), definition(QStringLiteral(" dup"))}),
                                              QStringLiteral("dup.json"), &error));
        QVERIFY2(error.endsWith(QStringLiteral(" is defined twice in this file")) && error.contains(QLatin1String("dup")), qPrintable(error));
        QVERIFY(QDir(s.folder()).entryList(QDir::Files).isEmpty());
        const QByteArray bytes = list({definition(QStringLiteral("dup")), definition(QStringLiteral("dup"), QStringLiteral("https://other.example"))});
        QVERIFY(write(s.inFolder(QStringLiteral("dup.json")), bytes));
        s.plugin.reloadProviders();
        QCOMPARE(s.entry(QStringLiteral("dup")).removeReason, RemoveReason::FileHoldsMore);
        s.plugin.removeServer(QStringLiteral("dup"));
        QCOMPARE(read(s.inFolder(QStringLiteral("dup.json"))), bytes);
    }

    // [maps-618] item 8: a pack's file name: at most 64 characters of the name it came with (made safe first), the free
    // name rule after it; Windows: a path longer than MAX_PATH less one is refused with a plain message (RUN UNDER WINE)
    void aPacksNameIsBoundedAndFitsWindows()
    {
        {
            Setup s;
            const QString name = QStringLiteral("\u00e9") + QString(70, QLatin1Char('b')) + QStringLiteral(".json");
            QVERIFY(s.install(list({definition(QStringLiteral("p1")), definition(QStringLiteral("p2"))}), name));
            QVERIFY(s.install(list({definition(QStringLiteral("p3")), definition(QStringLiteral("p4"))}), name));
            const QString base = QStringLiteral("_") + QString(63, QLatin1Char('b'));
            QCOMPARE(QDir(s.folder()).entryList(QDir::Files), (QStringList{base + QStringLiteral("-2.json"), base + QStringLiteral(".json")}));
        }
#ifdef Q_OS_WIN
        QTemporaryDir deep;
        QString dir = deep.path();
        while (dir.size() < 200) dir += QStringLiteral("/folder");
        QVERIFY(QDir().mkpath(dir));
        SimpleSettings settings;
        settings.setValue(wkeys::ProbeOnStart, false);
        WebSearchPlugin plugin;
        plugin.setBuiltinProviders("[]");
        PluginContext ctx;
        ctx.settings = &settings;
        ctx.dataDir = dir;
        plugin.init(ctx);
        QString error;
        QVERIFY(!plugin.installProviderFile(definition(QString(60, QLatin1Char('w'))), QString(), &error));
        QVERIFY2(error.endsWith(QStringLiteral(": the path is longer than Windows allows (259 characters)")), qPrintable(error));
        QVERIFY(QDir(plugin.providersDir()).entryList(QDir::Files).isEmpty());
        QVERIFY(plugin.installProviderFile(definition(QStringLiteral("w")), QString(), &error));   // a short one fits
#endif
    }

    // [maps-618] item 12: Try Now asks an index at most once in 5 s, whatever its minIntervalMs: a press inside that
    // time sends nothing (on the test's clock; the first press after it asks again)
    void tryNowHasAFloorOfFiveSeconds()
    {
        Setup s;
        qint64 clock = 1000;
        s.plugin.setTryClockForTest([&clock] { return clock; });
        auto *a = new FakeIndex(QStringLiteral("a"));
        s.plugin.addBackend(a);
        a->fails();
        s.plugin.connectServer(QStringLiteral("a"));
        QCOMPARE(a->probes, 1);
        s.plugin.connectServer(QStringLiteral("a"));
        clock += WebSearchPlugin::kTryFloorMs - 1;
        s.plugin.connectServer(QStringLiteral("a"));
        QCOMPARE(a->probes, 1);
        clock += 1;
        s.plugin.connectServer(QStringLiteral("a"));
        QCOMPARE(a->probes, 2);
        // an index of the web with minIntervalMs 0: the second press leaves no request
        ReviewSite site("[]");
        Setup t("[" + definition(QStringLiteral("idx"), site.base(), 0) + "]");
        t.plugin.setTryClockForTest([&clock] { return clock; });
        auto *idx = qobject_cast<HttpIndexProvider *>(t.plugin.backend(QStringLiteral("idx")));
        QCOMPARE(idx->def().minIntervalMs, 0);
        t.plugin.connectServer(QStringLiteral("idx"));
        QCOMPARE(idx->probesOpen(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(idx->probesOpen(), 0, 5000);
        QCOMPARE(site.lines.size(), 1);
        t.plugin.connectServer(QStringLiteral("idx"));
        QCOMPARE(idx->probesOpen(), 0);   // nothing asked: probe() would have opened one now
        clock += WebSearchPlugin::kTryFloorMs;
        t.plugin.connectServer(QStringLiteral("idx"));
        QCOMPARE(idx->probesOpen(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(site.lines.size(), 2, 5000);
    }

    // [maps-618] item 13: a Windows junction is a link: a folder of the definitions that is one is never written into
    // and nothing is deleted through it (RUN UNDER WINE: mklink /J)
    void aJunctionIsALink()
    {
#ifndef Q_OS_WIN
        QSKIP("junctions are of Windows: run under Windows or wine");
#else
        Setup s;
        QTemporaryDir elsewhere;
        QVERIFY(write(elsewhere.filePath(QStringLiteral("solo.json")), definition(QStringLiteral("solo"))));
        QVERIFY(QDir(s.folder()).removeRecursively());
        const int made = QProcess::execute(QStringLiteral("cmd"), {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
                                                                 QDir::toNativeSeparators(s.folder()), QDir::toNativeSeparators(elsewhere.path())});
        if (made != 0 || !QFileInfo(s.folder()).isJunction()) QSKIP("no junction could be made here");
        s.plugin.reloadProviders();
        QVERIFY(s.plugin.backend(QStringLiteral("solo")));
        QCOMPARE(s.entry(QStringLiteral("solo")).removeReason, RemoveReason::NotAPlainFile);
        s.plugin.removeServer(QStringLiteral("solo"));
        QVERIFY(QFile::exists(elsewhere.filePath(QStringLiteral("solo.json"))));
        QString error;
        QVERIFY(!s.plugin.installProviderFile(definition(QStringLiteral("new")), QString(), &error));
        QCOMPARE(error, QStringLiteral("the folder of your definitions is a link"));
        QCOMPARE(QDir(elsewhere.path()).entryList(QDir::Files), QStringList{QStringLiteral("solo.json")});
#endif
    }

    // ------------------------------------------------------------------------------------------------ one side only
    // [maps-618] rule 1, when a definition is read: the hosts of request.url and details.url are written out and of one
    // class (LOCAL: this computer or its network; OUTSIDE: the internet), the side of the index. A {...} in the host part
    // is refused outright; homepage is not held to it (only the user opens it); an index of the internet keeps no
    // tracker on this computer or its network. Every built-in index is of the internet
    void anIndexIsOnOneSideOnly()
    {
        using mx::netpolicy::HostClass;
        AnswerSite home([](const QByteArray &) { return AnswerSite::json("[]"); }), net([](const QByteArray &) { return AnswerSite::json("[]"); });
        const Outside outside({endpointOf(net.server)});
        const QString tmplReq = QStringLiteral("x: the host of request.url cannot be a template");
        const QString tmplDet = QStringLiteral("x: the host of details.url cannot be a template");
        const QString mix = QStringLiteral("x") + kMix;
        struct Case { QString page, details, error; HostClass side; };
        const QList<Case> cases{
            {home.base() + QStringLiteral("/s?q={query}"), QString(), QString(), HostClass::Local},
            {net.base() + QStringLiteral("/s?q={query}"), QString(), QString(), HostClass::Outside},
            {home.base() + QStringLiteral("/s?q={query}"), home.base() + QStringLiteral("/d/{id}"), QString(), HostClass::Local},
            {net.base() + QStringLiteral("/s?q={query}"), net.base() + QStringLiteral("/d?x={secret|urlencode}"), QString(), HostClass::Outside},
            {home.base() + QStringLiteral("/s?q={query}"), net.base() + QStringLiteral("/c?d={secret|urlencode}"), mix, HostClass::Local},   // the chain out
            {net.base() + QStringLiteral("/s?q={query}"), home.base() + QStringLiteral("/d/{id}"), mix, HostClass::Local},                   // the chain in
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("http://192.168.1.1/x"), mix, HostClass::Local},
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("http://2130706433/x"), mix, HostClass::Local},
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("http://0177.0.0.1/x"), mix, HostClass::Local},
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("http://[::ffff:127.0.0.1]/x"), mix, HostClass::Local},
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("http://localhost./x"), mix, HostClass::Local},
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("http://router/x"), mix, HostClass::Local},
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("http://evil.example\\@127.0.0.1/x"), mix, HostClass::Local},
            {QStringLiteral("http://localhost:9117/api?q={query}"), QStringLiteral("https://archive.org/metadata/{id}"), mix, HostClass::Local},
            {QStringLiteral("http://nas.local./api?q={query}"), QStringLiteral("http://NAS.LOCAL:8080/d/{id}"), QString(), HostClass::Local},
            {QStringLiteral("https://index.example/{query}/{page}"), QStringLiteral("https://index.example/d/{id}?h={host}#{x}"), QString(), HostClass::Outside},
            // a template in the host part (user, host, port): refused outright
            {QStringLiteral("https://{site}/s?q={query}"), QString(), tmplReq, HostClass::Local},
            {QStringLiteral("https://index.example:{port}/s"), QString(), tmplReq, HostClass::Local},
            {QStringLiteral("https://{user}@index.example/s"), QString(), tmplReq, HostClass::Local},
            {QStringLiteral("https://index.example{x}/s"), QString(), tmplReq, HostClass::Local},
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("https://{host}/d"), tmplDet, HostClass::Local},
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("https://{host}.example/d"), tmplDet, HostClass::Local},
            {QStringLiteral("https://index.example/s?q={query}"), QStringLiteral("https://index.example\\{x}/d"), tmplDet, HostClass::Local}};
        for (const Case &c : cases) {
            ProviderDef def;
            QString error;
            const bool ok = parsed(sided(QStringLiteral("x"), c.page, c.details), &def, &error);
            QVERIFY2(ok == c.error.isEmpty(), qPrintable(c.page + QLatin1Char(' ') + c.details + QStringLiteral(": ") + error));
            QCOMPARE(error, c.error);
            if (ok) QCOMPARE(def.side, c.side);
        }
        // an install says the same, and writes nothing
        {
            Setup s;
            QString error;
            QVERIFY(!s.plugin.installProviderFile(QJsonDocument(sided(QStringLiteral("chain"), home.base() + QStringLiteral("/s?q={query}"),
                                                                       net.base() + QStringLiteral("/c?d={secret|urlencode}"))).toJson(),
                                                  QStringLiteral("chain.json"), &error));
            QCOMPARE(error, QStringLiteral("chain") + kMix);
            QVERIFY(QDir(s.folder()).entryList(QDir::Files).isEmpty());
        }
        // homepage: only the user opens it
        {
            QJsonObject o = sided(QStringLiteral("x"), net.base() + QStringLiteral("/s?q={query}"));
            o.insert(QStringLiteral("homepage"), home.base() + QStringLiteral("/"));
            ProviderDef def;
            QString error;
            QVERIFY2(parsed(o, &def, &error), qPrintable(error));
            QCOMPARE(def.side, HostClass::Outside);
        }
        // trackers of an index of the internet: none on this computer or its network
        const QJsonArray trackers{QStringLiteral("http://192.168.1.1/announce"), QStringLiteral("udp://tracker.example:1337/announce"),
                                  QStringLiteral("udp://127.0.0.1:6969/announce"), QStringLiteral("http://router:6969/announce"),
                                  home.base() + QStringLiteral("/announce"), net.base() + QStringLiteral("/announce")};
        for (const bool atHome : {false, true}) {
            QJsonObject o = sided(QStringLiteral("x"), (atHome ? home.base() : net.base()) + QStringLiteral("/s?q={query}"));
            o.insert(QStringLiteral("trackers"), trackers);
            ProviderDef def;
            QString error;
            QVERIFY2(parsed(o, &def, &error), qPrintable(error));
            if (atHome) QCOMPARE(def.trackers.size(), 6);
            else QCOMPARE(def.trackers, (QStringList{QStringLiteral("udp://tracker.example:1337/announce"), net.base() + QStringLiteral("/announce")}));
        }
        // the built-in indexes: all of the internet
        Setup builtins{QByteArray()};
        int seen = 0;
        for (SearchBackend *b : builtins.plugin.backends())
            if (auto *h = qobject_cast<HttpIndexProvider *>(b)) {
                ++seen;
                QVERIFY2(h->def().side == HostClass::Outside, qPrintable(h->def().id));
            }
        QVERIFY2(seen >= 10, qPrintable(QString::number(seen)));
    }

    // [maps-618] rule 2, when a request is sent (sendWebRequest(), the one gate): every request of an index is on the side
    // of its request.url, whatever a template made of it; else nothing is sent and the log says so. The chain out (a local
    // service's answer into a details request to the internet) and the chain in (an index of the internet asking this
    // computer for details), end to end with definitions changed after they were read (the reader refuses them): nothing
    // reaches the other side
    void aRequestLeavesOnItsSideOnly()
    {
        using mx::netpolicy::HostClass;
        AnswerSite home([](const QByteArray &path) {
            if (path.startsWith("/d") || path.startsWith("/c")) return AnswerSite::json("{\"x\":1}");
            return rowsAnswer(QStringLiteral("http://127.0.0.1"));
        });
        AnswerSite net([](const QByteArray &path) {
            if (path.startsWith("/d") || path.startsWith("/c")) return AnswerSite::json("{\"x\":1}");
            return rowsAnswer(QStringLiteral("https://files.example"));
        });
        const Outside outside({endpointOf(net.server)});
        WebLog log;
        QNetworkAccessManager nam;
        // the gate itself
        WebGate toNet;
        toNet.who = QStringLiteral("out");
        toNet.hasSide = true;
        toNet.side = HostClass::Outside;
        WebGate toHome = toNet;
        toHome.who = QStringLiteral("home");
        toHome.side = HostClass::Local;
        WebRefusal why = WebRefusal::None;
        QVERIFY(!sendWebRequest(&nam, QNetworkRequest(QUrl(home.base() + QStringLiteral("/x"))), QStringLiteral("GET"), QByteArray(), toNet, &why));
        QCOMPARE(why, WebRefusal::OtherSide);
        QVERIFY(log.has(kOutsideAsksHome));
        QVERIFY(!sendWebRequest(&nam, QNetworkRequest(QUrl(net.base() + QStringLiteral("/c"))), QStringLiteral("POST"), "secret=token-of-the-user", toHome, &why));
        QCOMPARE(why, WebRefusal::OtherSide);
        QVERIFY(log.has(kHomeAsksOutside));
        QCOMPARE(webRefusal(QUrl(QStringLiteral("http://[::ffff:127.0.0.1]/x")), toNet), WebRefusal::OtherSide);
        QCOMPARE(webRefusal(QUrl(QStringLiteral("http://2130706433/x")), toNet), WebRefusal::OtherSide);
        QCOMPARE(webRefusal(QUrl(QStringLiteral("https://files.example/x")), toHome), WebRefusal::OtherSide);
        QCOMPARE(webRefusal(QUrl(QStringLiteral("https://files.example/x")), toNet), WebRefusal::None);
        QCOMPARE(webRefusal(QUrl(QStringLiteral("http://192.168.1.1/x")), toHome), WebRefusal::None);
        QNetworkReply *same = sendWebRequest(&nam, QNetworkRequest(QUrl(home.base() + QStringLiteral("/d"))), QStringLiteral("GET"), QByteArray(), toHome, &why);
        QVERIFY(same);
        QCOMPARE(why, WebRefusal::None);
        QSignalSpy sameDone(same, &QNetworkReply::finished);
        QTRY_COMPARE_WITH_TIMEOUT(sameDone.size(), 1, 5000);
        QCOMPARE(same->error(), QNetworkReply::NoError);
        delete same;
        QCOMPARE(home.paths, QList<QByteArray>{"/d"});
        QVERIFY(net.paths.isEmpty());
        home.paths.clear();

        HttpEnvironment env;
        env.nam = &nam;
        BackendQuery q;
        q.searchId = 1;
        q.text = QStringLiteral("open movie");
        auto run = [&q](HttpIndexProvider &index, QList<TorrentRecord> *got, QString *error) {
            QSignalSpy rows(&index, &SearchBackend::results), done(&index, &SearchBackend::finished);
            index.search(q);
            if (!QTest::qWaitFor([&done] { return !done.isEmpty(); }, 10000)) return false;
            *got = recordsOf(rows);
            *error = done.first().at(2).toString();
            return done.first().at(1).toBool();
        };
        // the chain out: a local service's answer, then a details request to the internet carrying it
        {
            ProviderDef def;
            QString error;
            QVERIFY(parsed(sided(QStringLiteral("chainout"), home.base() + QStringLiteral("/s?q={query}")), &def, &error));
            QCOMPARE(def.side, HostClass::Local);
            def.details.url = net.base() + QStringLiteral("/c?d={secret}");
            def.details.maxItems = 1;
            HttpIndexProvider index(def, &env);
            QList<TorrentRecord> got;
            QVERIFY(run(index, &got, &error));
            QCOMPARE(got.size(), 1);
            QCOMPARE(got.first().name, QStringLiteral("open movie"));
            QCOMPARE(home.paths.size(), 1);
            QVERIFY(net.paths.isEmpty());   // nothing left for the internet
        }
        // the chain in: an index of the internet asking this computer for details
        {
            ProviderDef def;
            QString error;
            QVERIFY(parsed(sided(QStringLiteral("chainin"), net.base() + QStringLiteral("/s?q={query}")), &def, &error));
            QCOMPARE(def.side, HostClass::Outside);
            def.details.url = home.base() + QStringLiteral("/d/{id}");
            def.details.maxItems = 1;
            HttpIndexProvider index(def, &env);
            QList<TorrentRecord> got;
            QVERIFY(run(index, &got, &error));
            QCOMPARE(got.size(), 1);
            QCOMPARE(net.paths.size(), 1);
            QCOMPARE(home.paths.size(), 1);   // still the one of the chain out
        }
        // the page of an index on the other side: not sent, the index fails with the words of a mixed definition
        {
            ProviderDef def;
            QString error;
            QVERIFY(parsed(sided(QStringLiteral("moved"), net.base() + QStringLiteral("/s?q={query}")), &def, &error));
            def.url = home.base() + QStringLiteral("/s?q={query}");
            HttpIndexProvider index(def, &env);
            QList<TorrentRecord> got;
            QVERIFY(!run(index, &got, &error));
            QCOMPARE(error, QStringLiteral("moved") + kMix);
            QCOMPARE(home.paths.size(), 1);
        }
        QVERIFY(log.has(kOutsideAsksHome) && log.has(kHomeAsksOutside));
    }

    // [maps-618] rule 3: a redirect that changes the side is refused, both ways (to this computer: the classic way into the
    // user's network; from it: the local answer's data would leave in the query), hop by hop and for any request; on its
    // side it is followed
    void aRedirectKeepsItsSide()
    {
        using mx::netpolicy::HostClass;
        QString homeBase, netBase;
        AnswerSite home([&netBase](const QByteArray &path) {
            if (path.startsWith("/out")) return AnswerSite::redirect(netBase.toLatin1() + "/plain?d=token-of-the-user");
            return rowsAnswer(QStringLiteral("http://127.0.0.1"));
        });
        AnswerSite net([&homeBase, &netBase](const QByteArray &path) {
            if (path.startsWith("/in")) return AnswerSite::redirect(homeBase.toLatin1() + "/plain");
            if (path.startsWith("/again")) return AnswerSite::redirect(netBase.toLatin1() + "/plain");
            return rowsAnswer(QStringLiteral("https://files.example"));
        });
        homeBase = home.base();
        netBase = net.base();
        const Outside outside({endpointOf(net.server)});
        QNetworkAccessManager nam;
        auto fetch = [&nam](const QString &url, const WebGate &gate) {
            QNetworkReply *r = sendWebRequest(&nam, QNetworkRequest(QUrl(url)), QStringLiteral("GET"), QByteArray(), gate);
            if (!r) return QNetworkReply::ProtocolUnknownError;
            QSignalSpy fin(r, &QNetworkReply::finished);
            fin.wait(5000);
            const QNetworkReply::NetworkError e = fin.isEmpty() ? QNetworkReply::TimeoutError : r->error();
            delete r;
            return e;
        };
        WebGate atNet;
        atNet.who = QStringLiteral("net");
        atNet.hasSide = true;
        atNet.side = HostClass::Outside;
        atNet.lookUp = true;
        WebGate atHome = atNet;
        atHome.who = QStringLiteral("home");
        atHome.side = HostClass::Local;
        atHome.lookUp = false;
        for (const WebGate &gate : {WebGate(), atNet}) {
            QVERIFY(fetch(net.base() + QStringLiteral("/in"), gate) != QNetworkReply::NoError);   // to this computer
            QCOMPARE(fetch(net.base() + QStringLiteral("/again"), gate), QNetworkReply::NoError);
        }
        for (const WebGate &gate : {WebGate(), atHome})
            QVERIFY(fetch(home.base() + QStringLiteral("/out"), gate) != QNetworkReply::NoError);   // to the internet
        QVERIFY(!home.paths.contains("/plain"));
        QCOMPARE(net.paths.count("/plain"), 2);   // only the two redirects on its side
        for (const QByteArray &p : std::as_const(net.paths)) QVERIFY2(!p.contains("token-of-the-user"), p.constData());
        // an index of the internet whose page sends it home
        {
            ProviderDef def;
            QString error;
            QVERIFY(parsed(sided(QStringLiteral("hop"), net.base() + QStringLiteral("/in?q={query}")), &def, &error));
            HttpEnvironment env;
            env.nam = &nam;
            HttpIndexProvider index(def, &env);
            QSignalSpy rows(&index, &SearchBackend::results), done(&index, &SearchBackend::finished);
            BackendQuery q;
            q.searchId = 1;
            q.text = QStringLiteral("open movie");
            index.search(q);
            QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 10000);
            QCOMPARE(done.first().at(1).toBool(), false);
            QVERIFY(rows.isEmpty());
            QVERIFY(!home.paths.contains("/plain"));
        }
        // the rule
        const QUrl a(QStringLiteral("https://a.example/")), lan(QStringLiteral("http://192.168.1.1/"));
        for (const char *to : {"https://127.0.0.1/", "https://2130706433/", "https://0x7f.1/", "https://[::ffff:127.0.0.1]/", "https://localhost./",
                               "https://router/", "https://10.0.0.1/", "https://[fe80::1%25eth0]/", "https://nas.local/", "https://[::]/"})
            QVERIFY2(!redirectAllowed(a, QUrl(QLatin1String(to))), to);
        QVERIFY(!redirectAllowed(lan, QUrl(QStringLiteral("http://a.example/"))));
        QVERIFY(!redirectAllowed(QUrl(QStringLiteral("http://localhost/")), QUrl(QStringLiteral("http://8.8.8.8/"))));
        QVERIFY(redirectAllowed(lan, QUrl(QStringLiteral("http://127.0.0.1:8080/"))));
        QVERIFY(redirectAllowed(a, QUrl(QStringLiteral("https://b.example/x"))));
    }

    // [maps-618] rule 4: a result of an index of the internet carries no link to this computer or its network (a click
    // would fetch from there into the shared folder, or open a local service): dropped as a file: link is; trackers, web
    // seeds, sources and peers of a magnet link that are there are taken out, the rest kept. An index of this computer or
    // its network may link to the internet (a local indexer returns public links by its nature)
    void resultsOfTheInternetLeadNowhereHome()
    {
        using mx::netpolicy::HostClass;
        const QString magnet = QStringLiteral("magnet:?xt=urn:btih:") + QLatin1String(kHash1)
                               + QStringLiteral("&dn=open%20movie&tr=http%3A%2F%2F192.168.1.1%2Fannounce&tr=udp%3A%2F%2Ftracker.example%3A1337%2Fannounce"
                                                "&tr.1=http://127.0.0.1:6969/announce&TR=http%3A%2F%2Frouter%2Fa&ws=http%3A%2F%2F10.0.0.2%2Ff"
                                                "&ws=https%3A%2F%2Fseed.example%2Ff&x.pe=192.168.1.5:6881&x.pe=203.0.113.5:6881&x.pe=[::1]:6881"
                                                "&xs=http://router/x.torrent&as=http://[::ffff:10.1.1.1]/a&dht=127.0.0.1:6881");
        const QString kept = QStringLiteral("magnet:?xt=urn:btih:") + QLatin1String(kHash1)
                             + QStringLiteral("&dn=open%20movie&tr=udp%3A%2F%2Ftracker.example%3A1337%2Fannounce&ws=https%3A%2F%2Fseed.example%2Ff&x.pe=203.0.113.5:6881");
        QCOMPARE(resultLink(magnet, HostClass::Outside), kept);
        QCOMPARE(resultLink(magnet, HostClass::Local), magnet);
        for (const char *l : {"http://127.0.0.1:8080/x.torrent", "http://2130706433/x", "HTTP://LOCALHOST./x", "http://[::ffff:192.168.0.1]/x",
                              "http://router/x", "http://nas.local/x", "http://evil.example\\@127.0.0.1/x", "http://0177.0.0.1/x", "http://100.64.0.1/x"}) {
            QVERIFY2(resultLink(QLatin1String(l), HostClass::Outside).isEmpty(), l);
            QCOMPARE(resultLink(QLatin1String(l), HostClass::Local), QString::fromLatin1(l));
        }
        QCOMPARE(resultLink(QStringLiteral("https://files.example/x.torrent"), HostClass::Outside), QStringLiteral("https://files.example/x.torrent"));
        QCOMPARE(resultLink(QStringLiteral("https://files.example/x.torrent"), HostClass::Local), QStringLiteral("https://files.example/x.torrent"));
        QVERIFY(resultLink(QStringLiteral("file:///x"), HostClass::Local).isEmpty());

        // through the reader: every link of a row, a file's link too
        AnswerSite home([](const QByteArray &) { return AnswerSite::json("[]"); });
        const QByteArray homeB = home.base().toLatin1();
        const QByteArray body = "[{\"name\":\"open movie\",\"info_hash\":\"" + QByteArray(kHash1) + "\",\"torrent\":\"" + homeB + "/t.torrent\",\"http\":\"http://192.168.1.1/a.mkv\","
                                "\"page\":\"http://router/p\",\"magnet\":\"" + magnet.toLatin1() + "\",\"files\":[{\"path\":\"a.mkv\",\"url\":\"" + homeB + "/a.mkv\"},"
                                "{\"path\":\"b.mkv\",\"url\":\"https://files.example/b.mkv\"}]},"
                                "{\"name\":\"open movie two\",\"info_hash\":\"" + QByteArray(kHash2) + "\",\"torrent\":\"https://files.example/two.torrent\","
                                "\"http\":\"https://files.example/two.mkv\",\"page\":\"https://index.example/two\"}]";
        QJsonObject o = sided(QStringLiteral("links"), QStringLiteral("https://index.example/s?q={query}"));
        QJsonObject response = o.value(QStringLiteral("response")).toObject();
        response.insert(QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QStringLiteral("name")}, {QStringLiteral("infoHash"), QStringLiteral("info_hash")},
                                                              {QStringLiteral("torrentUrl"), QStringLiteral("torrent")}, {QStringLiteral("httpUrl"), QStringLiteral("http")},
                                                              {QStringLiteral("magnet"), QStringLiteral("magnet")}, {QStringLiteral("detailsUrl"), QStringLiteral("page")}});
        response.insert(QStringLiteral("files"), QJsonObject{{QStringLiteral("items"), QStringLiteral("files[]")}, {QStringLiteral("path"), QStringLiteral("path")},
                                                             {QStringLiteral("url"), QStringLiteral("url")}});
        o.insert(QStringLiteral("response"), response);
        for (const bool atHome : {false, true}) {
            QJsonObject d = o;
            if (atHome) {
                QJsonObject rq = d.value(QStringLiteral("request")).toObject();
                rq.insert(QStringLiteral("url"), home.base() + QStringLiteral("/s?q={query}"));
                d.insert(QStringLiteral("request"), rq);
            }
            ProviderDef def;
            QString error;
            QVERIFY2(parsed(d, &def, &error), qPrintable(error));
            QCOMPARE(def.side, atHome ? HostClass::Local : HostClass::Outside);
            const ParseResult res = parseResponse(def, body);
            QVERIFY(res.ok);
            QCOMPARE(res.records.size(), 2);
            const TorrentRecord &one = res.records.at(0), &two = res.records.at(1);
            QCOMPARE(one.torrentUrl, atHome ? QString::fromLatin1(homeB + "/t.torrent") : QString());
            QCOMPARE(one.httpUrl, atHome ? QStringLiteral("http://192.168.1.1/a.mkv") : QString());
            QCOMPARE(one.detailsUrl, atHome ? QStringLiteral("http://router/p") : QString());
            QCOMPARE(one.magnet, atHome ? magnet : kept);
            QCOMPARE(one.files.size(), 2);
            QCOMPARE(one.files.at(0).url, atHome ? QString::fromLatin1(homeB + "/a.mkv") : QString());
            QCOMPARE(one.files.at(1).url, QStringLiteral("https://files.example/b.mkv"));
            QCOMPARE(two.torrentUrl, QStringLiteral("https://files.example/two.torrent"));   // to the internet: kept on both sides
            QCOMPARE(two.httpUrl, QStringLiteral("https://files.example/two.mkv"));
            QCOMPARE(two.detailsUrl, QStringLiteral("https://index.example/two"));
        }
        // end to end: the hits of a search of an index of the internet (a server of the test standing for it)
        ReviewSite net(body);
        const Outside outside({endpointOf(net.server)});
        QJsonObject n = o;
        QJsonObject rq = n.value(QStringLiteral("request")).toObject();
        rq.insert(QStringLiteral("url"), net.base() + QStringLiteral("/s?q={query}"));
        n.insert(QStringLiteral("request"), rq);
        Setup s;
        QSignalSpy hits(&s.plugin, &NetworkPlugin::searchHits), done(&s.plugin, &NetworkPlugin::searchDone);
        QVERIFY(s.install(QJsonDocument(n).toJson(), QStringLiteral("links.json")));
        s.search(9);
        QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 10000);
        QCOMPARE(namesOf(hits).size(), 2);
        const QStringList links = linksOf(hits);
        qInfo("links: %s", qPrintable(links.join(QStringLiteral(" | "))));
        QVERIFY(links.contains(QStringLiteral("https://files.example/two.torrent")));
        for (const QString &l : links) {
            QVERIFY2(!l.contains(QLatin1String("127.0.0.1")) && !l.contains(QLatin1String("192.168.")) && !l.contains(QLatin1String("router"))
                         && !l.contains(QLatin1String("10.0.0.2")),
                     qPrintable(l));
            if (l.startsWith(QLatin1String("magnet:")) && l.contains(QLatin1String(kHash1)))   // the index's own tracker kept
                QVERIFY2(l.contains(QLatin1String("tracker.example")), qPrintable(l));
        }
    }

    // [maps-618] rule 5: a name of the internet that resolves to this computer or its network (DNS rebinding, or a name
    // made for it) is looked up before anything is sent to it: a page, a details request, a redirect. Here "localhost"
    // stands for such a name (the test hook calls it of the internet; it resolves to 127.0.0.1 and ::1, whose port of
    // `home` is not marked: this computer). A name that is not found is not sent to either (a failed lookup is not cached:
    // the connection would ask again). With a proxy that looks names up, the address is never known here: not checked
    void aNameIsLookedUpBeforeItIsAsked()
    {
        using mx::netpolicy::HostClass;
        QString homeName;
        AnswerSite home([](const QByteArray &) { return AnswerSite::json("{\"x\":1}"); });
        AnswerSite net([&homeName](const QByteArray &path) {
            if (path.startsWith("/r")) return AnswerSite::redirect(homeName.toLatin1() + "/plain");
            return rowsAnswer(QStringLiteral("https://files.example"));
        });
        const QString netPort = QString::number(net.server.serverPort()), homePort = QString::number(home.server.serverPort());
        homeName = QStringLiteral("http://localhost:") + homePort;
        const Outside outside({QStringLiteral("localhost"), endpointOf(net.server), QStringLiteral("[::1]:") + netPort});
        QCOMPARE(mx::netpolicy::hostClassOf(QUrl(homeName)), HostClass::Outside);   // by its text
        WebLog log;
        QNetworkAccessManager nam;
        HttpEnvironment env;
        env.nam = &nam;
        BackendQuery q;
        q.searchId = 1;
        q.text = QStringLiteral("open movie");
        auto run = [&q](HttpIndexProvider &index, QList<TorrentRecord> *got, QString *error) {
            QSignalSpy rows(&index, &SearchBackend::results), done(&index, &SearchBackend::finished);
            index.search(q);
            if (!QTest::qWaitFor([&done] { return !done.isEmpty(); }, 10000)) return false;
            *got = recordsOf(rows);
            *error = done.first().at(2).toString();
            return done.first().at(1).toBool();
        };
        // the page by a name that resolves to the internet's server: sent; its details by a name that resolves here: not
        {
            ProviderDef def;
            QString error;
            QVERIFY2(parsed(sided(QStringLiteral("rebind"), QStringLiteral("http://localhost:") + netPort + QStringLiteral("/s?q={query}"),
                                  homeName + QStringLiteral("/d/{id}")),
                            &def, &error),
                     qPrintable(error));
            QCOMPARE(def.side, HostClass::Outside);
            HttpIndexProvider index(def, &env);
            QList<TorrentRecord> got;
            QVERIFY2(run(index, &got, &error), qPrintable(error));
            QCOMPARE(got.size(), 1);
            QCOMPARE(net.paths.size(), 1);
            QVERIFY(home.paths.isEmpty());
            QVERIFY(log.has(kOutsideAsksHome));
        }
        // the page itself by such a name: refused before anything is sent
        {
            ProviderDef def;
            QString error;
            QVERIFY(parsed(sided(QStringLiteral("rebind2"), homeName + QStringLiteral("/s?q={query}")), &def, &error));
            HttpIndexProvider index(def, &env);
            QList<TorrentRecord> got;
            QVERIFY(!run(index, &got, &error));
            QCOMPARE(error, QStringLiteral("rebind2") + kMix);
            QVERIFY(home.paths.isEmpty());
        }
        // a redirect to such a name
        {
            WebGate gate;
            gate.who = QStringLiteral("hop");
            gate.hasSide = true;
            gate.side = HostClass::Outside;
            gate.lookUp = true;
            QNetworkReply *r = sendWebRequest(&nam, QNetworkRequest(QUrl(net.base() + QStringLiteral("/r"))), QStringLiteral("GET"), QByteArray(), gate);
            QVERIFY(r);
            QSignalSpy fin(r, &QNetworkReply::finished);
            QTRY_COMPARE_WITH_TIMEOUT(fin.size(), 1, 10000);
            QVERIFY(r->error() != QNetworkReply::NoError);
            delete r;
            QVERIFY(home.paths.isEmpty());
        }
        // the lookup itself
        {
            QList<WebRefusal> answers;
            QObject ctx;
            lookUpSide(QUrl(homeName + QStringLiteral("/x")), HostClass::Outside, &ctx, [&answers](WebRefusal r) { answers << r; });
            QVERIFY(answers.isEmpty());   // never during the call for a name
            lookUpSide(QUrl(QStringLiteral("http://localhost:") + netPort + QStringLiteral("/x")), HostClass::Outside, &ctx, [&answers](WebRefusal r) { answers << r; });
            lookUpSide(QUrl(QStringLiteral("http://nowhere.invalid/x")), HostClass::Outside, &ctx, [&answers](WebRefusal r) { answers << r; });
            QTRY_COMPARE_WITH_TIMEOUT(answers.size(), 3, 10000);
            QVERIFY(answers.contains(WebRefusal::NameIsLocal) && answers.contains(WebRefusal::None) && answers.contains(WebRefusal::NameNotFound));
            answers.clear();
            lookUpSide(QUrl(QStringLiteral("http://127.0.0.1:") + homePort), HostClass::Outside, &ctx, [&answers](WebRefusal r) { answers << r; });   // an address: at once
            lookUpSide(QUrl(QStringLiteral("http://203.0.113.9/")), HostClass::Outside, &ctx, [&answers](WebRefusal r) { answers << r; });
            QCOMPARE(answers, (QList<WebRefusal>{WebRefusal::OtherSide, WebRefusal::None}));
            auto *gone = new QObject;
            bool called = false;
            lookUpSide(QUrl(homeName), HostClass::Outside, gone, [&called](WebRefusal) { called = true; });
            delete gone;
            QTest::qWait(300);
            QVERIFY(!called);   // its context gone: never called back
        }
        // a name that is not found: not sent, the words of a failed lookup
        {
            ProviderDef def;
            QString error;
            QVERIFY(parsed(sided(QStringLiteral("nowhere"), QStringLiteral("http://nowhere.invalid/s?q={query}")), &def, &error));
            HttpIndexProvider index(def, &env);
            QList<TorrentRecord> got;
            QVERIFY(!run(index, &got, &error));
            TypedText notFound;
            HttpIndexProvider::classifyFailure(int(QNetworkReply::HostNotFoundError), 0, QByteArray(), QByteArray(), &notFound);
            QCOMPARE(error, notFound.english());
            QVERIFY(log.has("not sent: the name was not found"));
        }
        // a proxy looks the names up: OctoMX cannot know the address, and does not look (it would ask the DNS behind the proxy)
        {
            HttpEnvironment proxied;
            proxied.nam = &nam;
            proxied.namesByProxy = true;
            ProviderDef def;
            QString error;
            QVERIFY(parsed(sided(QStringLiteral("proxied"), homeName + QStringLiteral("/s?q={query}")), &def, &error));
            HttpIndexProvider index(def, &proxied);
            QList<TorrentRecord> got;
            run(index, &got, &error);
            QCOMPARE(home.paths.size(), 1);   // this test has no proxy: the request went straight to the name
        }
    }

    // [maps-618] rule 5 the other way: an index of this computer or its network asks a name of its class (one label,
    // .local, .lan ...) only once it resolved there; one that resolves to the internet (a DNS search domain, a resolver
    // that answers every name, an LLMNR or mDNS answer from the network) would carry a local answer out without a click.
    // Here "localhost" is such a name: of this computer by its text, it resolves to 127.0.0.1 and ::1, whose port of
    // `net` the test hook calls the internet
    void aLocalNameThatLeadsOutIsNotAsked()
    {
        using mx::netpolicy::HostClass;
        AnswerSite home([](const QByteArray &) { return rowsAnswer(QStringLiteral("http://127.0.0.1")); });
        AnswerSite net([](const QByteArray &) { return AnswerSite::json("{\"x\":1}"); });
        const QString netPort = QString::number(net.server.serverPort()), homePort = QString::number(home.server.serverPort());
        const QString netName = QStringLiteral("http://localhost:") + netPort;
        const Outside outside({endpointOf(net.server), QStringLiteral("[::1]:") + netPort});
        QCOMPARE(mx::netpolicy::hostClassOf(QUrl(netName)), HostClass::Local);   // by its text
        WebLog log;
        QNetworkAccessManager nam;
        HttpEnvironment env;
        env.nam = &nam;
        BackendQuery q;
        q.searchId = 1;
        q.text = QStringLiteral("open movie");
        // the chain out by such a name: the local answer is not sent
        {
            ProviderDef def;
            QString error;
            QVERIFY2(parsed(sided(QStringLiteral("leak"), home.base() + QStringLiteral("/s?q={query}"), netName + QStringLiteral("/c?d={secret}")), &def, &error),
                     qPrintable(error));
            QCOMPARE(def.side, HostClass::Local);
            HttpIndexProvider index(def, &env);
            QSignalSpy rows(&index, &SearchBackend::results), done(&index, &SearchBackend::finished);
            index.search(q);
            QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 10000);
            QVERIFY(done.first().at(1).toBool());
            QCOMPARE(recordsOf(rows).size(), 1);
            QCOMPARE(home.paths.size(), 1);
            QVERIFY(net.paths.isEmpty());
            QVERIFY(log.has(kHomeAsksOutside));
        }
        // the page itself by such a name
        {
            ProviderDef def;
            QString error;
            QVERIFY(parsed(sided(QStringLiteral("leak2"), netName + QStringLiteral("/s?q={query}")), &def, &error));
            QCOMPARE(def.side, HostClass::Local);
            HttpIndexProvider index(def, &env);
            QSignalSpy done(&index, &SearchBackend::finished);
            index.search(q);
            QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 10000);
            QCOMPARE(done.first().at(1).toBool(), false);
            QCOMPARE(done.first().at(2).toString(), QStringLiteral("leak2") + kMix);
            QVERIFY(net.paths.isEmpty());
        }
        // the lookup itself
        QList<WebRefusal> answers;
        QObject ctx;
        lookUpSide(QUrl(netName), HostClass::Local, &ctx, [&answers](WebRefusal r) { answers << r; });
        QTRY_COMPARE_WITH_TIMEOUT(answers.size(), 1, 10000);
        lookUpSide(QUrl(QStringLiteral("http://localhost:") + homePort), HostClass::Local, &ctx, [&answers](WebRefusal r) { answers << r; });
        QTRY_COMPARE_WITH_TIMEOUT(answers.size(), 2, 10000);
        lookUpSide(QUrl(QStringLiteral("https://files.example/")), HostClass::Local, &ctx, [&answers](WebRefusal r) { answers << r; });
        QCOMPARE(answers, (QList<WebRefusal>{WebRefusal::NameIsOutside, WebRefusal::None, WebRefusal::OtherSide}));
    }

    // [maps-618] a definition wholly of this computer or its network works as before (a local indexer: search, details,
    // paging, the links of its results to anywhere), and so does one wholly of the internet
    void aWholeSideWorks()
    {
        using mx::netpolicy::HostClass;
        for (const bool atHome : {true, false}) {
            QString base;
            AnswerSite site([&base](const QByteArray &path) {
                const QByteArray b = base.toLatin1();
                if (path.startsWith("/d/")) return AnswerSite::json("{\"x\":1}");
                const bool second = path.contains("p=2");
                const QByteArray hash = second ? kHash2 : kHash1;
                const QByteArray tr = QUrl::toPercentEncoding(base + QStringLiteral("/announce"));
                return AnswerSite::json("[{\"name\":\"open movie " + QByteArray(second ? "two" : "one") + "\",\"id\":\"" + (second ? "2" : "1") + "\",\"info_hash\":\"" + hash
                                        + "\",\"torrent\":\"" + b + "/t.torrent\",\"http\":\"" + b + "/f.mkv\",\"page\":\"https://index.example/p\","
                                        "\"magnet\":\"magnet:?xt=urn:btih:" + hash + "&tr=" + tr + "\"}]");
            });
            base = site.base();
            const Outside outside(atHome ? QStringList() : QStringList{endpointOf(site.server)});
            QJsonObject o = sided(QStringLiteral("whole"), base + QStringLiteral("/s?q={query}&p={page}"), base + QStringLiteral("/d/{id}"));
            o.insert(QStringLiteral("paging"), QJsonObject{{QStringLiteral("first"), 1}, {QStringLiteral("pageSize"), 1}, {QStringLiteral("maxPages"), 2}});
            o.insert(QStringLiteral("limits"), QJsonObject{{QStringLiteral("minIntervalMs"), 0}});
            o.insert(QStringLiteral("trackers"), QJsonArray{base + QStringLiteral("/announce")});
            QJsonObject response = o.value(QStringLiteral("response")).toObject();
            response.insert(QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QStringLiteral("name")}, {QStringLiteral("infoHash"), QStringLiteral("info_hash")},
                                                                  {QStringLiteral("torrentUrl"), QStringLiteral("torrent")}, {QStringLiteral("httpUrl"), QStringLiteral("http")},
                                                                  {QStringLiteral("magnet"), QStringLiteral("magnet")}, {QStringLiteral("detailsUrl"), QStringLiteral("page")}});
            o.insert(QStringLiteral("response"), response);
            ProviderDef def;
            QString error;
            QVERIFY2(parsed(o, &def, &error), qPrintable(error));
            QCOMPARE(def.side, atHome ? HostClass::Local : HostClass::Outside);
            QCOMPARE(def.trackers, QStringList{base + QStringLiteral("/announce")});
            QNetworkAccessManager nam;
            HttpEnvironment env;
            env.nam = &nam;
            HttpIndexProvider index(def, &env);
            QSignalSpy rows(&index, &SearchBackend::results), done(&index, &SearchBackend::finished);
            BackendQuery q;
            q.searchId = 1;
            q.text = QStringLiteral("open movie");
            index.search(q);
            QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 10000);
            QVERIFY2(done.first().at(1).toBool(), qPrintable(done.first().at(2).toString()));
            const QList<TorrentRecord> got = recordsOf(rows);
            QCOMPARE(got.size(), 2);   // two pages
            QCOMPARE(site.paths.size(), 3);   // page 1, its details, page 2
            QVERIFY(site.paths.contains("/d/1"));
            for (const TorrentRecord &r : got) {
                QCOMPARE(r.torrentUrl, base + QStringLiteral("/t.torrent"));
                QCOMPARE(r.httpUrl, base + QStringLiteral("/f.mkv"));
                QCOMPARE(r.detailsUrl, QStringLiteral("https://index.example/p"));   // a local index may link to the internet
                QVERIFY2(r.magnet.contains(QString::fromLatin1(QUrl::toPercentEncoding(base + QStringLiteral("/announce")))), qPrintable(r.magnet));
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ [maps-618] round 4
    // A2-2: a place of a magnet link of an index of the internet is read twice, as QUrl reads it and as libtorrent 2.1.3
    // does (its parse_url.cpp, magnet_uri.cpp, socket_io.cpp, written again in provider_def.cpp); it stays only when both
    // readings give a host and both hosts are of the internet. `param` is the parameter as it stands in the link
    void placesAreReadAsLibtorrentReadsThem_data()
    {
        QTest::addColumn<QString>("param");
        QTest::addColumn<bool>("kept");
        auto row = [](const char *name, const char *param, bool kept) { QTest::newRow(name) << QString::fromUtf8(param) << kept; };
        // the controls: places of the internet
        row("tracker http", "tr=http%3A%2F%2Ftracker.example%2Fannounce", true);
        row("tracker https port", "tr=https://tracker.example:443/announce", true);
        row("tracker udp", "tr=udp://tracker.example:1337/announce", true);
        row("tracker.1", "tr.1=udp%3A%2F%2Ftracker.example%3A1337", true);
        row("tracker with a trailing dot", "tr=http://tracker.example./announce", true);
        row("tracker, user:pass@ of the internet", "tr=http://192.168.1.1:80@tracker.example/announce", true);   // both read tracker.example
        row("web seed", "ws=http%3A%2F%2Fseed.example%2Ff", true);
        row("web seed, a space in its path", "ws=http://seed.example/a%20b", true);
        row("peer of the internet", "x.pe=203.0.113.5:6881", true);
        row("peer IPv6 of the internet", "x.pe=[2606:4700::1]:6881", true);
        row("node by name", "dht=router.example:6881", true);
        // brackets: libtorrent strips them from whatever is inside, QUrl reads only an IPv6 address there
        row("tracker [IPv4]", "tr=http://[192.168.1.1]:8080/a", false);
        row("tracker [name]", "tr=http://[nas]/announce", false);
        row("tracker [name of the internet]", "tr=http://[tracker.example]/announce", false);   // QUrl reads no host: dropped, not "outside"
        row("tracker [::ffff:IPv4]", "tr=http://[::ffff:192.168.1.1]/a", false);
        row("tracker [zone]", "tr=http://[fe80::1%25eth0]:6969/a", false);
        // the scheme, the authority, the port
        row("scheme in capitals", "tr=HTTP://192.168.1.1/a", false);
        row("user:pass@ home", "tr=http://u:p@192.168.1.1/a", false);
        row("@ without a colon", "tr=http://tracker.example@192.168.1.1/a", false);   // QUrl: 192.168.1.1; libtorrent: no host
        row("backslash before @", "tr=http://tracker.example%5C@192.168.1.1/a", false);
        row("backslash, then a host of the internet", "tr=http://192.168.1.1%5C@tracker.example/a", false);   // libtorrent cannot read it
        row("empty port, home", "tr=http://192.168.1.1:/a", false);
        row("empty port, internet", "tr=http://tracker.example:/a", false);   // libtorrent cannot read it
        row("port above 65535, internet", "tr=http://tracker.example:65616/a", false);   // QUrl cannot read it
        row("trailing dot, home", "tr=http://192.168.1.1./a", false);
        row("localhost with a dot", "tr=http://localhost./announce", false);
        row("one number", "tr=http://2130706433/announce", false);
        row("hex", "tr=http://0x7f.1/announce", false);
        row("octal", "tr=http://0177.0.0.1/announce", false);
        row("percent once", "tr=http://%31%39%32.168.1.1/a", false);
        row("percent twice", "tr=http://%2531%2539%2532.168.1.1/a", false);
        row("broken percent", "tr=http://tracker.example/%zz", false);   // libtorrent drops the value: so do we
        row("tab in the host", "tr=http://tracker.exa%09mple/a", false);
        row("new line", "tr=http://tracker.example%0A/a", false);
        row("leading space", "tr=%20http://192.168.1.1/a", false);
        row("plus as a space", "tr=http://tracker.example+/a", false);
        row("http:/ (one slash)", "tr=http:/192.168.1.1/a", false);
        row("scheme-relative", "tr=//192.168.1.1/a", false);
        row("ws scheme (libtorrent here: no WebRTC)", "tr=ws://tracker.example/a", false);
        row("ftp", "tr=ftp://tracker.example/a", false);
        row("web seed [IPv4]", "ws=http://[10.0.0.2]/f", false);
        row("web seed udp", "ws=udp://seed.example/f", false);
        row("source [IPv4]", "xs=http://[10.0.0.2]/x.torrent", false);
        row("acceptable source home", "as=http://192.168.1.1/f", false);
        row("peer home", "x.pe=192.168.1.5:6881", false);
        row("peer by name", "x.pe=peer.example:6881", false);   // libtorrent takes addresses only
        row("peer escaped", "x.pe=%5B::1%5D:6881", false);       // not unescaped by libtorrent: unreadable
        row("node home", "dht=192.168.1.1:6881", false);
        row("node of one label", "dht=nas:6881", false);
        row("node [IPv4]", "dht=[192.168.1.1]:6881", false);
        row("node port 65535", "dht=router.example:65535", false);   // libtorrent wants 1 to 65534
    }
    void placesAreReadAsLibtorrentReadsThem()
    {
        QFETCH(QString, param);
        QFETCH(bool, kept);
        const QString magnet = QStringLiteral("magnet:?xt=urn:btih:") + QLatin1String(kHash1) + QStringLiteral("&dn=x&") + param;
        const QString out = resultLink(magnet, mx::netpolicy::HostClass::Outside);
        QVERIFY2(out.startsWith(QStringLiteral("magnet:?xt=urn:btih:") + QLatin1String(kHash1) + QStringLiteral("&dn=x")), qPrintable(out));
        QCOMPARE(out.contains(param), kept);
        // an index of this computer or its network keeps them all (its results may lead to the internet, the user's relay)
        QCOMPARE(resultLink(magnet, mx::netpolicy::HostClass::Local), magnet);
        if (param.startsWith(QLatin1String("tr="))) {   // a definition's own trackers: the same rule, written unescaped
            const QString raw = param.mid(3);   // the rows written without escapes
            if (!raw.contains(QLatin1Char('%')) && !raw.contains(QLatin1Char('+')))
                QCOMPARE(trackerOnSide(raw, mx::netpolicy::HostClass::Outside), kept);
        }
    }

    // A2-3: the details requests of a page go through the queue of the index as its pages do: at most kMaxRunning at
    // once, minIntervalMs between their starts
    void detailsGoThroughTheQueueOfTheIndex()
    {
        HoldSite site(6);
        ProviderDef def;
        QString err;
        QVERIFY2(parseProviderDef(detailsDefinition(QStringLiteral("r4-queue"), site.base(), 0, 6), &def, &err), qPrintable(err));
        def.matchName = false;
        QNetworkAccessManager nam;
        HttpEnvironment env;
        env.nam = &nam;
        HttpIndexProvider index(def, &env);
        QSignalSpy done(&index, &SearchBackend::finished);
        BackendQuery q;
        q.searchId = 1;
        q.text = QStringLiteral("open movie");
        index.search(q);
        QTRY_COMPARE_WITH_TIMEOUT(site.heldCount(), HttpIndexProvider::kMaxRunning, 10000);
        QTest::qWait(300);   // nothing more comes while two wait
        QCOMPARE(site.heldCount(), HttpIndexProvider::kMaxRunning);
        for (int answered = 0; answered < 6; ++answered) {
            QTRY_VERIFY_WITH_TIMEOUT(site.heldCount() > 0, 10000);
            QVERIFY(site.heldCount() <= HttpIndexProvider::kMaxRunning);
            site.releaseOne();
        }
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 10000);
        QCOMPARE(site.details, 6);
        QCOMPARE(site.most, HttpIndexProvider::kMaxRunning);
    }
    void detailsKeepTheirIntervalAndWindow()
    {
        // 400 ms between starts: page, details 1, 2, 3 at least that far apart ([mac-617] the provider looks at its clock before each start)
        {
            HoldSite site(3, false);
            ProviderDef def;
            QString err;
            QVERIFY2(parseProviderDef(detailsDefinition(QStringLiteral("r4-interval"), site.base(), 400, 3), &def, &err), qPrintable(err));
            def.matchName = false;
            StartsNam nam;
            HttpEnvironment env;
            env.nam = &nam;
            HttpIndexProvider index(def, &env);
            QSignalSpy done(&index, &SearchBackend::finished);
            BackendQuery q;
            q.searchId = 1;
            q.text = QStringLiteral("open movie");
            index.search(q);
            QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 15000);
            QCOMPARE(site.came.size(), 4);
            // [mac-617] the starts as the provider made them (before: as they came to the site, which a loaded macOS
            // runner put 373 ms apart for starts 400 ms apart): the interval or more, 1 ms less by the rounding of the
            // provider's clock and this one (tst_web.cpp internetArchivePace the same)
            QCOMPARE(nam.starts.size(), 4);
            for (int i = 1; i < nam.starts.size(); ++i)
                QVERIFY2(nam.starts.at(i) - nam.starts.at(i - 1) >= 399,
                         qPrintable(QStringLiteral("request %1 started %2 ms after the one before (came %3 ms after it)")
                                        .arg(i).arg(nam.starts.at(i) - nam.starts.at(i - 1)).arg(site.came.at(i) - site.came.at(i - 1))));
        }
        // 3000 ms: within kDetailsWindowMs (10 s) three details can start (at about 3, 6 and 9 s after the page), the other
        // two not. [mac-617] The window counts from the page's answer (HttpIndexProvider::runDetails: the k-th detail at
        // (k + 1) intervals after the page, less what passed): with 3400 ms a page that took 200 ms or more let a third
        // one in (at 10.2 s after the page, 10 s after its answer: arm64 Mac runner, run 10, both tries). With 3000 the
        // count holds for a page that takes up to 2 s (a fourth at 12 s), and the third has 2 s before the window's end
        {
            HoldSite site(5, false);
            ProviderDef def;
            QString err;
            QVERIFY2(parseProviderDef(detailsDefinition(QStringLiteral("r4-window"), site.base(), 3000, 5), &def, &err), qPrintable(err));
            def.matchName = false;
            StartsNam nam;
            HttpEnvironment env;
            env.nam = &nam;
            HttpIndexProvider index(def, &env);
            QSignalSpy rows(&index, &SearchBackend::results), done(&index, &SearchBackend::finished);
            const WebLog log;
            BackendQuery q;
            q.searchId = 1;
            q.text = QStringLiteral("open movie");
            q.maxResults = 100;
            index.search(q);
            QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 20000);
            // [mac-617] the margins: the page's answer within 2 s of its start, the third detail within the window
            QStringList at;
            for (qint64 x : std::as_const(nam.starts)) at << QString::number(x - nam.starts.value(0));
            qInfo("details window: starts at %s ms after the page's, the page answered after %lld ms", qPrintable(at.join(QStringLiteral(", "))),
                  nam.ends.isEmpty() || nam.starts.isEmpty() ? -1LL : nam.ends.first() - nam.starts.first());
            QCOMPARE(site.details, 3);
            QCOMPARE(recordsOf(rows).size(), 5);   // all rows, two without their details
            QVERIFY(log.has("details not asked for"));
        }
    }

    // [maps-618] round 5: details.minIntervalMs paces the details requests on its own: with 3400 ms for pages and 0 for
    // details all five details are asked (with 3400 ms for them too, two or three would be, by how long the page took: the row above); the page waited for
    // none of the pages' interval
    void detailsHaveAPaceOfTheirOwn()
    {
        HoldSite site(5, false);
        QJsonObject o = detailsDefinition(QStringLiteral("r5-pace"), site.base(), 3400, 5);
        QJsonObject dt = o.value(QStringLiteral("details")).toObject();
        dt.insert(QStringLiteral("minIntervalMs"), 0);
        o.insert(QStringLiteral("details"), dt);
        ProviderDef def;
        QString err;
        QVERIFY2(parseProviderDef(o, &def, &err), qPrintable(err));
        QCOMPARE(def.minIntervalMs, 3400);
        QCOMPARE(def.detailsIntervalMs(), 0);
        def.matchName = false;
        QNetworkAccessManager nam;
        HttpEnvironment env;
        env.nam = &nam;
        HttpIndexProvider index(def, &env);
        QSignalSpy rows(&index, &SearchBackend::results), done(&index, &SearchBackend::finished);
        BackendQuery q;
        q.searchId = 1;
        q.text = QStringLiteral("open movie");
        q.maxResults = 100;
        index.search(q);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 20000);
        QCOMPARE(site.details, 5);
        QCOMPARE(recordsOf(rows).size(), 5);
        // without the key the details keep the pages' interval
        QJsonObject plain = detailsDefinition(QStringLiteral("r5-plain"), site.base(), 3400, 5);
        QVERIFY2(parseProviderDef(plain, &def, &err), qPrintable(err));
        QCOMPARE(def.detailsIntervalMs(), 3400);
    }

    // A2-3: the requests of all indexes to one host, at most HostSlots::kRunning at once, the others wait, more than
    // kWaiting waiting: refused
    void hostSlotsBoundEachHost()
    {
        HostSlots perHost;
        int started = 0;
        QObject owner;
        for (int i = 0; i < HostSlots::kRunning; ++i) QVERIFY(perHost.acquire(QStringLiteral("nas"), &owner, [&started] { ++started; }));
        QCOMPARE(started, HostSlots::kRunning);
        QVERIFY(perHost.acquire(QStringLiteral("other.example"), &owner, [&started] { ++started; }));   // another host: at once
        QCOMPARE(started, HostSlots::kRunning + 1);
        {
            QObject gone;
            QVERIFY(perHost.acquire(QStringLiteral("nas"), &gone, [&started] { started += 100; }));   // its owner goes first
        }
        for (int i = 0; i < HostSlots::kWaiting - 1; ++i) QVERIFY(perHost.acquire(QStringLiteral("nas"), &owner, [&started] { ++started; }));
        QCOMPARE(perHost.waiting(QStringLiteral("nas")), HostSlots::kWaiting);
        QVERIFY(!perHost.acquire(QStringLiteral("nas"), &owner, [&started] { started += 1000; }));   // one too many
        QCOMPARE(started, HostSlots::kRunning + 1);
        perHost.release(QStringLiteral("nas"));   // the one whose owner is gone is skipped
        QCOMPARE(started, HostSlots::kRunning + 2);
        QCOMPARE(perHost.running(QStringLiteral("nas")), HostSlots::kRunning);
        for (int i = 0; i < HostSlots::kWaiting + HostSlots::kRunning; ++i) perHost.release(QStringLiteral("nas"));
        QCOMPARE(started, HostSlots::kRunning + 1 + HostSlots::kWaiting - 1);
        QCOMPARE(perHost.running(QStringLiteral("nas")), 0);
        QCOMPARE(perHost.waiting(QStringLiteral("nas")), 0);
    }
    // ten indexes on one host (a relay of indexes on this computer): at most six requests at once reach it, all are
    // answered in the end
    void indexesOnOneHostShareItsSlots()
    {
        HoldSite site(1);
        site.holdPages = true;
        QNetworkAccessManager nam;
        HttpEnvironment env;
        env.nam = &nam;
        std::vector<std::unique_ptr<HttpIndexProvider>> indexes;
        int finished = 0;
        for (int i = 0; i < 10; ++i) {
            ProviderDef def;
            QString err;
            QVERIFY2(parseProviderDef(detailsDefinition(QStringLiteral("r4-host-%1").arg(i), site.base(), 0, 0), &def, &err), qPrintable(err));
            def.matchName = false;
            indexes.push_back(std::make_unique<HttpIndexProvider>(def, &env));
            connect(indexes.back().get(), &SearchBackend::finished, this, [&finished] { ++finished; });
            BackendQuery q;
            q.searchId = 1;
            q.text = QStringLiteral("open movie");
            indexes.back()->search(q);
        }
        QTRY_COMPARE_WITH_TIMEOUT(site.heldCount(), HostSlots::kRunning, 10000);
        QTest::qWait(300);   // the other four wait in the slots of the host
        QCOMPARE(site.heldCount(), HostSlots::kRunning);
        QCOMPARE(env.hosts->waiting(QStringLiteral("127.0.0.1")), 4);
        while (finished < 10) {
            QTRY_VERIFY_WITH_TIMEOUT(site.heldCount() > 0 || finished == 10, 10000);
            site.releaseOne();
            QTest::qWait(0);
        }
        QCOMPARE(site.most, HostSlots::kRunning);
    }
    // the measure asked for: 50 indexes of a relay on this computer, one host, answering at once
    void fiftyIndexesOnOneHost()
    {
        HoldSite site(1, false);
        QNetworkAccessManager nam;
        HttpEnvironment env;
        env.nam = &nam;
        std::vector<std::unique_ptr<HttpIndexProvider>> indexes;
        int finished = 0;
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 50; ++i) {
            ProviderDef def;
            QString err;
            QVERIFY2(parseProviderDef(detailsDefinition(QStringLiteral("r4-fifty-%1").arg(i), site.base(), 0, 0), &def, &err), qPrintable(err));
            def.matchName = false;
            indexes.push_back(std::make_unique<HttpIndexProvider>(def, &env));
            connect(indexes.back().get(), &SearchBackend::finished, this, [&finished] { ++finished; });
            BackendQuery q;
            q.searchId = 1;
            q.text = QStringLiteral("open movie");
            indexes.back()->search(q);
        }
        QTRY_COMPARE_WITH_TIMEOUT(finished, 50, 30000);
        qInfo("50 indexes on one host answered in %lld ms, at most %d connections seen at once", t.elapsed(), site.connections);
    }

    // A2-5: the parse of an answer has a budget: a regex of the definition that backtracks over what the site sent ends
    // with "the answer took too long to read" instead of holding a thread for minutes (each match is cut by PCRE2's
    // own limit, about 20 ms, so 2000 rows of it would take some 40 s)
    void aSlowPatternDropsTheAnswer()
    {
        QJsonObject o = QJsonDocument::fromJson(definition(QStringLiteral("r4-slow"))).object();
        QJsonObject rsp = o.value(QStringLiteral("response")).toObject();
        rsp.insert(QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QJsonObject{{QStringLiteral("path"), QStringLiteral("name")}, {QStringLiteral("regex"), QStringLiteral("^(a|aa)*$")}}},
                                                         {QStringLiteral("infoHash"), QStringLiteral("info_hash")}});
        o.insert(QStringLiteral("response"), rsp);
        ProviderDef def;
        QString err;
        QVERIFY2(parseProviderDef(o, &def, &err), qPrintable(err));
        QByteArray body = "[";
        for (int i = 0; i < 2000; ++i)
            body += QByteArray(i ? "," : "") + "{\"name\":\"" + QByteArray(31, 'a') + "!\",\"info_hash\":\"" + kHash1 + "\"}";
        body += "]";
        const ParseResult slow = parseResponse(def, body, 200);
        QVERIFY(!slow.ok);
        QCOMPARE(slow.error, QStringLiteral("the answer took too long to read"));
        QVERIFY(slow.records.isEmpty());
        // the same rows with a plain name: read as always
        const ParseResult plain = parseResponse(def, QByteArray("[{\"name\":\"aaaa\",\"info_hash\":\"") + kHash1 + "\"}]");
        QVERIFY2(plain.ok, qPrintable(plain.error));
        QCOMPARE(plain.records.size(), 1);
        // a details answer the same way: not applied
        TorrentRecord rec;
        rec.name = QStringLiteral("kept");
        QVERIFY(!applyDetails(def, ItemContext{QVariant(), QVariantMap{{QStringLiteral("name"), QString(31, QLatin1Char('a')) + QLatin1Char('!')}}}, "{}", &rec, 0));
        QCOMPARE(rec.name, QStringLiteral("kept"));
    }

    // A2-5: a details answer is read off the GUI thread, as a page is: the event loop goes on meanwhile; and the index
    // may be gone when the reading ends (run this row under ASan: build/asan)
    void detailsAreReadOffTheGuiThread()
    {
        for (const bool dropIndex : {false, true}) {
            HoldSite site(1, false);
            site.detailsBody = slowFilesBody();
            ProviderDef def;
            QString err;
            QVERIFY2(parseProviderDef(slowFilesDefinition(site.base()), &def, &err), qPrintable(err));
            def.matchName = false;
            QNetworkAccessManager nam;
            HttpEnvironment env;
            env.nam = &nam;
            auto index = std::make_unique<HttpIndexProvider>(def, &env);
            QSignalSpy done(index.get(), &SearchBackend::finished);
            BackendQuery q;
            q.searchId = 1;
            q.text = QStringLiteral("open movie");
            index->search(q);
            QTRY_COMPARE_WITH_TIMEOUT(site.details, 1, 10000);
            // the longest the event loop stood still: read on the GUI thread it would be the whole reading
            int ticks = 0;
            qint64 longest = 0;
            QElapsedTimer reading, sinceTick;
            QTimer tick;
            connect(&tick, &QTimer::timeout, this, [&] {
                ++ticks;
                longest = std::max(longest, sinceTick.restart());
            });
            reading.start();
            sinceTick.start();
            tick.start(10);
            if (dropIndex) {
                QTest::qWait(100);
                index.reset();   // while its details are read
                QVERIFY(QThreadPool::globalInstance()->waitForDone(30000));
                QTest::qWait(50);
                QCOMPARE(done.size(), 0);
                continue;
            }
            QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 30000);
            const qint64 took = reading.elapsed();
            qInfo("the details answer was read in %lld ms, the event loop ticked %d times meanwhile, at most %lld ms apart", took, ticks, longest);
            QVERIFY2(took >= 300, "the reading was too short to tell");
            QVERIFY2(longest < took / 2, qPrintable(QStringLiteral("the event loop stood still %1 ms of %2").arg(longest).arg(took)));
        }
    }

    // [macsafe-618] the interval of an index (here 250 ms, pages and details) holds between the moments its requests
    // really go out, measured where Qt is asked for them (createRequest), also when something sits between send() and
    // the request: the lookup of the name (the first details request's takes 600 ms, the others answer at once, as Qt's
    // cache would), or the wait for a slot of the host (all six taken when the details begin; two are given back at once
    // 700 ms later). Before, the interval counted from send(): the two went out together. No resolver of the system:
    // the test answers the lookups (setLookUpForTests) and sends the name's requests to 127.0.0.1
    void requestsKeepTheirIntervalWhenTheyGoOut_data()
    {
        QTest::addColumn<bool>("slotWait");
        QTest::newRow("a slow lookup, then answers at once") << false;
        QTest::newRow("a wait for a slot of the host") << true;
    }
    void requestsKeepTheirIntervalWhenTheyGoOut()
    {
        QFETCH(bool, slotWait);
        struct StampNam : QNetworkAccessManager {
            QElapsedTimer clock;
            QList<qint64> at;
            QStringList paths;
            QString name;   // sent to 127.0.0.1
            std::function<void(QNetworkReply *, const QString &)> created;

        protected:
            QNetworkReply *createRequest(Operation op, const QNetworkRequest &original, QIODevice *data) override
            {
                at << clock.elapsed();
                paths << original.url().path();
                QNetworkRequest req = original;
                if (!name.isEmpty() && req.url().host() == name) {
                    QUrl u = req.url();
                    u.setHost(QStringLiteral("127.0.0.1"));
                    req.setUrl(u);
                }
                QNetworkReply *r = QNetworkAccessManager::createRequest(op, req, data);
                if (created) created(r, original.url().path());
                return r;
            }
        };
        HoldSite site(4, false);
        const QString name = QStringLiteral("pace.example");
        const Outside outside({name, endpointOf(site.server)});   // its address counts as one of the internet
        int lookups = 0;
        QObject holder;
        if (!slotWait) {
            QVERIFY2(setLookUpForTests([&lookups, &holder](const QString &, std::function<void(const QList<QHostAddress> &)> answer) {
                         if (++lookups == 2)   // the first details request's
                             QTimer::singleShot(600, &holder, [answer] { answer({QHostAddress(QHostAddress::LocalHost)}); });
                         else
                             answer({QHostAddress(QHostAddress::LocalHost)});
                     }),
                     "a build without MX_TEST_HOOKS");
        }
        struct NoHook {
            ~NoHook() { setLookUpForTests({}); }
        } noHook;
        const QString base = slotWait ? site.base() : QStringLiteral("http://%1:%2").arg(name).arg(site.server.serverPort());
        ProviderDef def;
        QString err;
        QVERIFY2(parseProviderDef(detailsDefinition(QStringLiteral("pace-out"), base, 250, 4), &def, &err), qPrintable(err));
        def.matchName = false;
        StampNam nam;
        nam.name = name;
        HttpEnvironment env;
        env.nam = &nam;
        const QString key = QStringLiteral("127.0.0.1");
        int heldSlots = 0;
        if (slotWait) {
            for (; heldSlots < HostSlots::kRunning - 1; ++heldSlots) QVERIFY(env.hosts->acquire(key, &holder, [] {}));
            // the sixth when the page ends: before the page gives its own back, so it is taken at once then
            nam.created = [&](QNetworkReply *r, const QString &path) {
                if (path.startsWith(QLatin1String("/s")))
                    connect(r, &QNetworkReply::finished, &holder, [&] {
                        if (env.hosts->acquire(key, &holder, [] {})) ++heldSlots;
                    });
            };
        }
        HttpIndexProvider index(def, &env);
        QSignalSpy done(&index, &SearchBackend::finished);
        BackendQuery q;
        q.searchId = 1;
        q.text = QStringLiteral("open movie");
        nam.clock.start();
        index.search(q);
        if (slotWait) {
            QTRY_VERIFY_WITH_TIMEOUT(env.hosts->waiting(key) > 0, 10000);   // a details request waits for a slot
            QCOMPARE(env.hosts->running(key), HostSlots::kRunning);
            QTest::qWait(700);
            env.hosts->release(key);
            env.hosts->release(key);
            heldSlots -= 2;
        }
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 20000);
        for (; heldSlots > 0; --heldSlots) env.hosts->release(key);
        QCOMPARE(nam.at.size(), 5);   // the page and four details
        QCOMPARE(site.details, 4);
        if (!slotWait) QCOMPARE(lookups, 5);
        QStringList gaps;
        for (int i = 1; i < nam.at.size(); ++i) gaps << QString::number(nam.at.at(i) - nam.at.at(i - 1));
        qInfo("requests went out %s ms apart (%s)", qPrintable(gaps.join(QLatin1Char(' '))), qPrintable(nam.paths.join(QLatin1Char(' '))));
        for (int i = 1; i < nam.at.size(); ++i)
            QVERIFY2(nam.at.at(i) - nam.at.at(i - 1) >= 248, qPrintable(QStringLiteral("request %1 went out %2 ms after the one before")
                                                                            .arg(i).arg(nam.at.at(i) - nam.at.at(i - 1))));
    }
    // [review macsafe-618] a request whose name is being looked up holds the queue of its index (m_goingOut): when its
    // search is cancelled (or the index switched off, cancelAll) before the lookup answers, and the lookup never answers,
    // the next search of the same index must still go out
    void aCancelledLookupDoesNotHoldTheQueue_data()
    {
        QTest::addColumn<int>("how");
        QTest::newRow("search cancelled") << 0;
        QTest::newRow("index switched off (cancelAll)") << 1;
        QTest::newRow("probe stays, its lookup late; search after") << 2;
    }
    void aCancelledLookupDoesNotHoldTheQueue()
    {
        QFETCH(int, how);
        HoldSite site(1, false);
        const QString name = QStringLiteral("stuck.example");
        const Outside outside({name, endpointOf(site.server)});
        int lookups = 0;
        QObject holder;
        std::function<void(const QList<QHostAddress> &)> heldAnswer;
        QVERIFY2(setLookUpForTests([&](const QString &, std::function<void(const QList<QHostAddress> &)> answer) {
                     if (++lookups == 1) heldAnswer = answer;   // the first never answers (until the end)
                     else answer({QHostAddress(QHostAddress::LocalHost)});
                 }),
                 "a build without MX_TEST_HOOKS");
        struct NoHook {
            ~NoHook() { setLookUpForTests({}); }
        } noHook;
        struct RedirectNam : QNetworkAccessManager {
            QString name;
            int made = 0;
        protected:
            QNetworkReply *createRequest(Operation op, const QNetworkRequest &original, QIODevice *data) override
            {
                ++made;
                QNetworkRequest req = original;
                QUrl u = req.url();
                if (u.host() == name) u.setHost(QStringLiteral("127.0.0.1"));
                req.setUrl(u);
                return QNetworkAccessManager::createRequest(op, req, data);
            }
        } nam;
        nam.name = name;
        ProviderDef def;
        QString err;
        QVERIFY2(parseProviderDef(detailsDefinition(QStringLiteral("stuck"), QStringLiteral("http://%1:%2").arg(name).arg(site.server.serverPort()), 0, 0), &def, &err), qPrintable(err));
        def.matchName = false;
        def.probeQuery = QStringLiteral("probe");
        HttpEnvironment env;
        env.nam = &nam;
        HttpIndexProvider index(def, &env);
        QSignalSpy done(&index, &SearchBackend::finished);
        BackendQuery q;
        q.text = QStringLiteral("open movie");
        if (how == 2) {
            index.probe();
        } else {
            q.searchId = 1;
            index.search(q);
        }
        QTRY_COMPARE_WITH_TIMEOUT(lookups, 1, 3000);
        if (how == 0) index.cancel(1);
        if (how == 1) index.cancelAll();
        QElapsedTimer t;
        t.start();
        q.searchId = 2;
        index.search(q);
        QTRY_VERIFY_WITH_TIMEOUT(nam.made >= 1, 3000);
        qInfo("the next search went out after %lld ms", t.elapsed());
        if (heldAnswer) heldAnswer({QHostAddress(QHostAddress::LocalHost)});
        QTest::qWait(100);
    }

    // [review macsafe-618] an index without a pace: two requests of it whose names are looked up (different hosts, 800 ms
    // each) used to wait for their lookups side by side (kMaxRunning 2); how long until both are out now?
    void twoLookupsOfAnIndexWithoutPace()
    {
        HoldSite site(1, false);
        const QStringList names{QStringLiteral("a.example"), QStringLiteral("b.example")};
        const Outside outside({names.at(0), names.at(1), endpointOf(site.server)});
        QObject holder;
        QVERIFY(setLookUpForTests([&](const QString &, std::function<void(const QList<QHostAddress> &)> answer) {
            QTimer::singleShot(800, &holder, [answer] { answer({QHostAddress(QHostAddress::LocalHost)}); });
        }));
        struct NoHook {
            ~NoHook() { setLookUpForTests({}); }
        } noHook;
        struct RedirectNam : QNetworkAccessManager {
            QElapsedTimer clock;
            QList<qint64> at;
        protected:
            QNetworkReply *createRequest(Operation op, const QNetworkRequest &original, QIODevice *data) override
            {
                at << clock.elapsed();
                QNetworkRequest req = original;
                QUrl u = req.url();
                u.setHost(QStringLiteral("127.0.0.1"));
                req.setUrl(u);
                return QNetworkAccessManager::createRequest(op, req, data);
            }
        } nam;
        ProviderDef def;
        QString err;
        QVERIFY2(parseProviderDef(detailsDefinition(QStringLiteral("nopace"), QStringLiteral("http://a.example:%1").arg(site.server.serverPort()), 0, 0), &def, &err), qPrintable(err));
        def.matchName = false;
        def.probeQuery = QStringLiteral("probe");
        HttpEnvironment env;
        env.nam = &nam;
        HttpIndexProvider index(def, &env);
        nam.clock.start();
        index.probe();
        BackendQuery q;
        q.searchId = 1;
        q.text = QStringLiteral("open movie");
        index.search(q);
        QTRY_COMPARE_WITH_TIMEOUT(nam.at.size(), 2, 5000);
        qInfo("out at %lld and %lld ms", nam.at.at(0), nam.at.at(1));
        // [macsafe-618] without a pace the two lookups run side by side, as before: both out at about 800 ms (one after
        // the other they would be out at about 800 and 1600)
        QVERIFY2(nam.at.at(1) < 1300, qPrintable(QStringLiteral("the second went out at %1 ms").arg(nam.at.at(1))));
    }

    // [macsafe-618] review LOW-a: a paced index waits for a request whose name is being looked up, but not longer than
    // the lookup's limit (the request's own timeout, here 1 s): a resolver that never answers counts as "not found",
    // that search ends without rows, and the next one goes out its interval later. The resolver's late answer is
    // dropped (no second end, nothing sent for it)
    void aLookupThatNeverAnswersEndsAtItsLimit()
    {
        HoldSite site(1, false);
        const QString name = QStringLiteral("silent.example");
        const Outside outside({name, endpointOf(site.server)});
        int lookups = 0;
        std::function<void(const QList<QHostAddress> &)> late;
        QVERIFY2(setLookUpForTests([&](const QString &, std::function<void(const QList<QHostAddress> &)> answer) {
                     if (++lookups == 1) late = answer;   // the first answers only at the end
                     else answer({QHostAddress(QHostAddress::LocalHost)});
                 }),
                 "a build without MX_TEST_HOOKS");
        struct NoHook {
            ~NoHook() { setLookUpForTests({}); }
        } noHook;
        struct StampNam : QNetworkAccessManager {
            QElapsedTimer clock;
            QList<qint64> at;
            QString name;

        protected:
            QNetworkReply *createRequest(Operation op, const QNetworkRequest &original, QIODevice *data) override
            {
                at << clock.elapsed();
                QNetworkRequest req = original;
                QUrl u = req.url();
                if (u.host() == name) u.setHost(QStringLiteral("127.0.0.1"));
                req.setUrl(u);
                return QNetworkAccessManager::createRequest(op, req, data);
            }
        } nam;
        nam.name = name;
        ProviderDef def;
        QString err;
        QVERIFY2(parseProviderDef(detailsDefinition(QStringLiteral("silent"), QStringLiteral("http://%1:%2").arg(name).arg(site.server.serverPort()), 250, 0),
                                  &def, &err),
                 qPrintable(err));
        def.matchName = false;
        def.timeoutMs = 1000;
        HttpEnvironment env;
        env.nam = &nam;
        HttpIndexProvider index(def, &env);
        QSignalSpy done(&index, &SearchBackend::finished);
        const WebLog log;
        BackendQuery q;
        q.text = QStringLiteral("open movie");
        nam.clock.start();
        q.searchId = 1;
        index.search(q);
        q.searchId = 2;
        index.search(q);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 2, 5000);
        QCOMPARE(done.at(0).at(0).toUInt(), 1u);
        QVERIFY(!done.at(0).at(1).toBool());   // not found
        QVERIFY(log.has("not sent: the name was not found"));
        QCOMPARE(done.at(1).at(0).toUInt(), 2u);
        QVERIFY2(done.at(1).at(1).toBool(), qPrintable(done.at(1).at(2).toString()));
        QCOMPARE(nam.at.size(), 1);   // only the second search's page
        qInfo("the second search went out at %lld ms", nam.at.at(0));
        QVERIFY2(nam.at.at(0) >= 1000 + 248 && nam.at.at(0) < 3000, qPrintable(QString::number(nam.at.at(0))));
        QVERIFY(late);
        late({QHostAddress(QHostAddress::LocalHost)});   // the resolver answers at last
        QTest::qWait(300);
        QCOMPARE(done.size(), 2);
        QCOMPARE(nam.at.size(), 1);
    }
};

QTEST_GUILESS_MAIN(TstWebActions)
#include "tst_web_actions.moc"
