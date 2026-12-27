/*
 *
tiBackup - A intelligent desktop/standalone backup system daemon

Copyright (C) 2014 Rene Hadler, rene@hadler.me, https://hadler.me

    This file is part of tiBackup.

    tiBackup is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    tiBackup is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with tiBackup.  If not, see <http://www.gnu.org/licenses/>.

*/

#include "webui/webfrontend.h"

#include <QHttpServer>
#include <QHttpServerRequest>
#include <QHttpServerResponder>
#include <QHttpServerResponse>
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
#include <QHttpHeaders>   // added in Qt 6.7; Ubuntu 24.04 (Qt 6.4) lacks it
#endif
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
#include <QHttpServerWebSocketUpgradeResponse>
#endif
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QNetworkRequest>
#include <QPointer>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslServer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <QUrlQuery>
#include <QWebSocket>

#include <functional>
#include <memory>

#include "ipc/frame.h"
#include "webui/backendclient.h"

namespace {

QByteArray contentTypeFor(const QString &path)
{
    const QString p = path.toLower();
    if(p.endsWith(".html") || p.endsWith(".htm")) return "text/html; charset=utf-8";
    if(p.endsWith(".js") || p.endsWith(".mjs"))   return "text/javascript; charset=utf-8";
    if(p.endsWith(".css"))   return "text/css; charset=utf-8";
    if(p.endsWith(".json"))  return "application/json";
    if(p.endsWith(".svg"))   return "image/svg+xml";
    if(p.endsWith(".png"))   return "image/png";
    if(p.endsWith(".jpg") || p.endsWith(".jpeg")) return "image/jpeg";
    if(p.endsWith(".webp"))  return "image/webp";
    if(p.endsWith(".ico"))   return "image/x-icon";
    if(p.endsWith(".woff2")) return "font/woff2";
    if(p.endsWith(".woff"))  return "font/woff";
    if(p.endsWith(".ttf"))   return "font/ttf";
    if(p.endsWith(".map"))   return "application/json";
    if(p.endsWith(".txt"))   return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

constexpr const char *kSessionCookie = "tibackup_sid";

// Session token from a Cookie header, empty if there is none. Anything longer than a
// real token (43 characters) is ignored so it cannot inflate the frames we send to
// the daemon.
constexpr int kMaxTokenLength = 128;

QString sessionFromCookieHeader(const QByteArray &header)
{
    const QList<QByteArray> parts = header.split(';');
    for(const QByteArray &p : parts)
    {
        const QByteArray t = p.trimmed();
        const int eq = t.indexOf('=');
        if(eq > 0 && t.left(eq) == kSessionCookie)
        {
            const QByteArray token = t.mid(eq + 1);
            return token.size() <= kMaxTokenLength ? QString::fromUtf8(token) : QString();
        }
    }
    return QString();
}

// Builds the Set-Cookie value from the daemon's "session" instruction.
QByteArray sessionCookie(const QJsonObject &session, bool secure)
{
    const bool set = session["action"].toString() == QLatin1String("set");
    QByteArray c = QByteArray(kSessionCookie) + '=';
    if(set)
        c += session["token"].toString().toUtf8();
    c += "; HttpOnly; SameSite=Strict; Path=/";
    if(secure)
        c += "; Secure";
    c += "; Max-Age=" + QByteArray::number(set ? session["maxAge"].toInt() : 0);
    return c;
}

using Headers = QList<QPair<QByteArray, QByteArray>>;

void send(QHttpServerResponder &responder, const QByteArray &mimeType, const QByteArray &body,
          QHttpServerResponse::StatusCode status, const Headers &headers)
{
    QHttpServerResponse resp(mimeType, body, status);
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
    QHttpHeaders h = resp.headers();
    for(const auto &[name, value] : headers)
        h.append(name, value);
    resp.setHeaders(std::move(h));
#else
    for(const auto &[name, value] : headers)
        resp.addHeader(name, value);
#endif
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    responder.sendResponse(resp);
#else
    resp.write(std::move(responder));
#endif
}

void sendJson(QHttpServerResponder &responder, const QByteArray &body, int status,
              const QByteArray &setCookie = QByteArray())
{
    // Stop content-type sniffing (defence-in-depth against a browser treating a
    // JSON body as something executable).
    Headers headers{{"X-Content-Type-Options", "nosniff"}};
    if(!setCookie.isEmpty())
        headers.emplaceBack("Set-Cookie", setCookie);
    send(responder, "application/json", body,
         static_cast<QHttpServerResponse::StatusCode>(status), headers);
}

// Static asset with the full set of browser hardening headers: no MIME sniffing,
// no framing (clickjacking), no URL leak via Referer. The Content-Security-Policy
// is a REAL HTTP header here because browsers ignore frame-ancestors in the <meta>
// form. HSTS only on TLS. The policy mirrors the <meta> in index.html; keep the two
// in sync.
void sendAsset(QHttpServerResponder &responder, const QByteArray &mimeType,
               const QByteArray &body, bool secure)
{
    Headers headers{
        {"X-Content-Type-Options", "nosniff"},
        {"X-Frame-Options", "DENY"},
        {"Referrer-Policy", "no-referrer"},
        {"Content-Security-Policy",
         "default-src 'self'; script-src 'self' 'unsafe-eval'; style-src 'self' 'unsafe-inline'; "
         "img-src 'self' data:; font-src 'self'; connect-src 'self'; object-src 'none'; "
         "base-uri 'self'; form-action 'self'; frame-ancestors 'none'"},
    };
    if(secure)
        headers.emplaceBack("Strict-Transport-Security", "max-age=31536000");
    send(responder, mimeType, body, QHttpServerResponse::StatusCode::Ok, headers);
}

QString methodName(QHttpServerRequest::Method m)
{
    switch(m)
    {
    case QHttpServerRequest::Method::Get:    return QStringLiteral("GET");
    case QHttpServerRequest::Method::Post:   return QStringLiteral("POST");
    case QHttpServerRequest::Method::Put:    return QStringLiteral("PUT");
    case QHttpServerRequest::Method::Delete: return QStringLiteral("DELETE");
    default:                                 return QString();
    }
}

#if QT_VERSION < QT_VERSION_CHECK(6, 5, 0)
// Qt 6.4 (Ubuntu 24.04) needs direct access to the client socket for two reasons:
//  - Its QHttpServerResponder keeps a raw socket pointer, so answering after the
//    client has disconnected is a use-after-free. The socket is passed on as `peer`
//    to be able to tell.
//  - It upgrades to a WebSocket only if handleRequest() claims the request.
class HttpServer64 : public QAbstractHttpServer
{
public:
    using Handler = std::function<void(const QHttpServerRequest &, QHttpServerResponder &&, QObject *peer)>;

    HttpServer64(Handler handler, QObject *parent)
        : QAbstractHttpServer(parent), m_handler(std::move(handler)) {}

protected:
    bool handleRequest(const QHttpServerRequest &request, QTcpSocket *socket) override
    {
        const bool upgrade = request.value("Upgrade").toLower() == "websocket" &&
                             request.value("Connection").toLower().contains("upgrade");
        if(upgrade)   // refused ones are answered by missingHandler()
            return request.url().path() == QLatin1String("/ws");
        m_handler(request, makeResponder(request, socket), socket);
        return true;
    }
    void missingHandler(const QHttpServerRequest &request, QTcpSocket *socket) override
    {
        m_handler(request, makeResponder(request, socket), socket);
    }

private:
    Handler m_handler;
};
#endif

} // namespace

WebFrontend::WebFrontend(BackendClient *backend, const QJsonObject &hello, QObject *parent)
    : QObject(parent), m_backend(backend), m_http(nullptr),
      m_config(hello["web"].toObject()), m_version(hello["version"].toString())
{
    const QJsonObject tls = hello["tls"].toObject();
    m_tls     = tls["enabled"].toBool();
    m_tlsCert = tls["cert"].toString().toLatin1();
    m_tlsKey  = tls["key"].toString().toLatin1();
    m_docroot = m_config["docroot"].toString();

    // No routes: the daemon owns the API's route table, everything else is static.
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    auto *http = new QHttpServer(this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    http->setMissingHandler(this,
        [this](const QHttpServerRequest &req, QHttpServerResponder &responder) {
            handle(req, std::move(responder));
        });
#else
    http->setMissingHandler(
        [this](const QHttpServerRequest &req, QHttpServerResponder &&responder) {
            handle(req, std::move(responder));
        });
#endif
    m_http = http;
#else
    m_http = new HttpServer64(
        [this](const QHttpServerRequest &req, QHttpServerResponder &&responder, QObject *peer) {
            handle(req, std::move(responder), peer);
        }, this);
#endif

    setupWebSocket();
}

WebFrontend::ListenResult WebFrontend::listen()
{
    const QString bindAddr = m_config["bind"].toString();
    const quint16 port     = static_cast<quint16>(m_config["port"].toInt());

    // A custom web/docroot may date from when the UI was served by root and be out of
    // reach for this user; the packaged files keep the UI usable.
    const auto usable = [](const QString &dir) { return QFileInfo(dir + QStringLiteral("/index.html")).isReadable(); };
    const QString packaged = QStringLiteral("/var/lib/tibackup/www");
    if(!usable(m_docroot))
    {
        qWarning("web UI files in %s are missing or not readable for this user", qPrintable(m_docroot));
        if(usable(packaged))
            m_docroot = packaged;
    }

    const ListenResult result = bindServer(bindAddr, port);
    if(result != ListenResult::Ok)
    {
        qCritical("failed to bind %s:%u", qPrintable(bindAddr), port);
        return result;
    }
    qInfo("tiBackup web UI listening on %s://%s:%u (docroot %s)",
          m_tls ? "https" : "http", qPrintable(bindAddr), port, qPrintable(m_docroot));
    return ListenResult::Ok;
}

WebFrontend::ListenResult WebFrontend::bindServer(const QString &bindAddr, quint16 port)
{
    QHostAddress addr(bindAddr);
    if(addr.isNull())
    {
        qWarning("invalid bind address '%s', using 127.0.0.1", qPrintable(bindAddr));
        addr = QHostAddress(QStringLiteral("127.0.0.1"));
    }

    QTcpServer *server = nullptr;
    if(m_tls)
    {
        const QList<QSslCertificate> certs = QSslCertificate::fromData(m_tlsCert, QSsl::Pem);
        QSslKey key(m_tlsKey, QSsl::Rsa, QSsl::Pem);
        if(key.isNull())
            key = QSslKey(m_tlsKey, QSsl::Ec, QSsl::Pem);
        if(certs.isEmpty() || key.isNull())
        {
            qCritical("TLS is configured but the certificate or key could not be loaded");
            return ListenResult::Misconfigured;   // never fall back to plain HTTP
        }

        QSslConfiguration ssl = QSslConfiguration::defaultConfiguration();
        ssl.setLocalCertificate(certs.first());
        ssl.setPrivateKey(key);

        auto *sslServer = new QSslServer(this);
        sslServer->setSslConfiguration(ssl);
        server = sslServer;
    }
    else
    {
        server = new QTcpServer(this);
    }

    if(!server->listen(addr, port))
    {
        qWarning("listen failed: %s", qPrintable(server->errorString()));
        return ListenResult::Failed;
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    return m_http->bind(server) ? ListenResult::Ok : ListenResult::Failed;
#else
    m_http->bind(server);   // returns void in Qt 6.4
    return ListenResult::Ok;
#endif
}

void WebFrontend::handle(const QHttpServerRequest &request, QHttpServerResponder &&responder,
                         QObject *peer)
{
    if(request.url().path().startsWith(QLatin1String("/api/")))
    {
        relayApi(request, std::move(responder), peer);
        return;
    }
    QHttpServerResponder r(std::move(responder));
    serveStatic(request, r);
}

void WebFrontend::relayApi(const QHttpServerRequest &request, QHttpServerResponder &&responder,
                           QObject *peer)
{
    // Shared because std::function needs a copyable callable.
    const auto out = std::make_shared<QHttpServerResponder>(std::move(responder));

    const QString method = methodName(request.method());
    if(method.isEmpty())
    {
        sendJson(*out, "{\"error\":\"method not allowed\"}", 405);
        return;
    }

    const QByteArray body = request.body();
    if(body.size() > qsizetype(ipc::kMaxRequestBody))
    {
        sendJson(*out, "{\"error\":\"request too large\"}", 413);
        return;
    }

    QJsonObject h;
    h["method"]  = method;
    h["path"]    = request.url().path(QUrl::FullyEncoded);
    h["query"]   = request.query().toString(QUrl::FullyEncoded);
    h["session"] = sessionFromCookieHeader(request.value("Cookie"));
    h["csrf"]    = QString::fromUtf8(request.value("X-CSRF-Token"));
    h["client"]  = request.remoteAddress().toString();

    // The daemon drops the whole connection over an oversized header, which would
    // take everybody's UI down; turn such a request away here.
    if(QJsonDocument(h).toJson(QJsonDocument::Compact).size() > qsizetype(ipc::kMaxRequestHeader) - 256)
    {
        sendJson(*out, "{\"error\":\"request header too large\"}", 431);
        return;
    }

    m_backend->request(h, body, [out, tls = m_tls, tracked = peer != nullptr, guard = QPointer<QObject>(peer)]
                                (const QJsonObject &reply, const QByteArray &data) {
        if(tracked && !guard)
            return;   // client is gone
        const QJsonValue session = reply["session"];
        sendJson(*out, data, reply["status"].toInt(500),
                 session.isObject() ? sessionCookie(session.toObject(), tls) : QByteArray());
    });
}

void WebFrontend::serveStatic(const QHttpServerRequest &request, QHttpServerResponder &responder)
{
    QString path = request.url().path();

    if(path.isEmpty() || path == QLatin1String("/"))
        path = QStringLiteral("/index.html");

    // Collapse any ".." and build the absolute target under the docroot.
    const QString rel = QDir::cleanPath(path);             // begins with '/'
    const QString full = m_docroot + rel;

    const QString canonicalDoc  = QDir(m_docroot).canonicalPath();
    const QFileInfo fi(full);
    const QString canonicalFull = fi.canonicalFilePath();

    // Reject traversal / missing files; require the resolved path to stay inside docroot.
    if(canonicalDoc.isEmpty() || canonicalFull.isEmpty() ||
       !(canonicalFull == canonicalDoc || canonicalFull.startsWith(canonicalDoc + QLatin1Char('/'))) ||
       !fi.isFile())
    {
        sendJson(responder, "{\"error\":\"not found\"}", 404);
        return;
    }

    QFile f(canonicalFull);
    if(!f.open(QIODevice::ReadOnly))
    {
        sendJson(responder, "{\"error\":\"not found\"}", 404);
        return;
    }

    sendAsset(responder, contentTypeFor(canonicalFull), f.readAll(), m_tls);
}

// ---- live updates (/ws) -----------------------------------------------------
// The daemon has to be asked whether the session is valid, which is asynchronous,
// while Qt's upgrade verifier must answer immediately. So a handshake that carries a
// session cookie is accepted, but nothing is sent on the socket until the daemon has
// confirmed the session; otherwise it is closed right away.

void WebFrontend::setupWebSocket()
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    m_http->addWebSocketUpgradeVerifier(this,
        [](const QHttpServerRequest &req) -> QHttpServerWebSocketUpgradeResponse {
            if(req.url().path() != QLatin1String("/ws") ||
               sessionFromCookieHeader(req.value("Cookie")).isEmpty())
                return QHttpServerWebSocketUpgradeResponse::deny();
            return QHttpServerWebSocketUpgradeResponse::accept();
        });
#endif
    connect(m_http, &QAbstractHttpServer::newWebSocketConnection, this, &WebFrontend::acceptPending);

    connect(m_backend, &BackendClient::subscribed, this, [this](qint64 id, bool ok) {
        const auto it = m_clients.find(id);
        if(it == m_clients.end())
            return;
        if(!ok)
        {
            dropSocket(id, true);
            return;
        }
        it->authorized = true;

        QJsonObject hello;
        hello["type"]    = QStringLiteral("hello");
        hello["version"] = m_version;
        it->socket->sendTextMessage(QString::fromUtf8(QJsonDocument(hello).toJson(QJsonDocument::Compact)));
    });
    connect(m_backend, &BackendClient::unsubscribed, this, [this](qint64 id) { dropSocket(id, true); });
    connect(m_backend, &BackendClient::event, this, [this](qint64 id, const QByteArray &payload) {
        const auto it = m_clients.constFind(id);
        if(it != m_clients.cend() && it->authorized)
            it->socket->sendTextMessage(QString::fromUtf8(payload));
    });
}

void WebFrontend::acceptPending()
{
    while(m_http->hasPendingWebSocketConnections())
    {
        std::unique_ptr<QWebSocket> sock = m_http->nextPendingWebSocketConnection();
        if(!sock)
            break;
        QWebSocket *ws = sock.release();
        ws->setParent(this);

        const qint64 id = m_backend->subscribe(
            sessionFromCookieHeader(ws->request().rawHeader("Cookie")));
        m_clients.insert(id, Client{ws, false});

        connect(ws, &QWebSocket::disconnected, this, [this, id]() {
            if(m_clients.contains(id))
                m_backend->unsubscribe(id);
            dropSocket(id, false);
        });
    }
}

void WebFrontend::dropSocket(qint64 id, bool unauthorized)
{
    QWebSocket *ws = m_clients.take(id).socket;
    if(!ws)
        return;
    if(unauthorized)
        ws->close(QWebSocketProtocol::CloseCodePolicyViolated, QStringLiteral("unauthorized"));
    ws->deleteLater();
}
