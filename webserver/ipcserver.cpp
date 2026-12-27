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

#include "webserver/ipcserver.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>

#include <cerrno>
#include <cstring>
#include <iostream>
#include <vector>

#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "ticonf.h"
#include "backupmanager.h"
#include "webserver/apidispatcher.h"
#include "webserver/apirouter.h"
#include "webserver/auth/sessionstore.h"
#include "webserver/eventhub.h"

namespace {

// System user the web front end runs as (created by the package postinst). On
// purpose NOT the "tibackup" user: that one runs the pre/post-backup scripts and
// may have been granted sudo rules by the admin.
constexpr const char *kWebUser = "tibackup-web";

struct WebConfig
{
    QString bind;
    int     port = 8877;
    QString docroot;
    QString tlsCert;   // paths
    QString tlsKey;

    bool tls() const { return !tlsCert.isEmpty() && !tlsKey.isEmpty(); }
};

WebConfig readWebConfig()
{
    tiConfMain cfg;
    WebConfig w;

    w.docroot = cfg.getValue("web/docroot").toString();
    if(w.docroot.isEmpty())
        w.docroot = QStringLiteral("/var/lib/tibackup/www");

    w.bind = cfg.getValue("web/bind").toString();
    if(w.bind.isEmpty())
        w.bind = QStringLiteral("127.0.0.1");

    bool ok = false;
    const int port = static_cast<int>(cfg.getValue("web/port").toUInt(&ok) & 0xFFFF);
    if(ok && port != 0)
        w.port = port;

    // Dev/CI test overrides (only honoured when the env var is set), so the web UI
    // can be exercised without editing the root-owned /etc/tibackup/main.conf.
    if(qEnvironmentVariableIsSet("TIBACKUP_WEB_DOCROOT"))
        w.docroot = qEnvironmentVariable("TIBACKUP_WEB_DOCROOT");
    if(qEnvironmentVariableIsSet("TIBACKUP_WEB_PORT"))
        w.port = static_cast<int>(qEnvironmentVariable("TIBACKUP_WEB_PORT").toUInt() & 0xFFFF);

    w.tlsCert = cfg.getValue("web/tls_cert").toString();
    w.tlsKey  = cfg.getValue("web/tls_key").toString();

    // If no explicit cert/key are configured, fall back to the auto-generated
    // self-signed pair under <config-dir>/pki (created by the package postinst or
    // `tiBackup --regenerate-web-cert`). Only when BOTH files are actually present;
    // explicit web/tls_cert + web/tls_key take precedence.
    if(w.tlsCert.isEmpty() && w.tlsKey.isEmpty())
    {
        const QString confDir = QFileInfo(tibackup_config::mainConfigFile()).absolutePath();
        const QString defCert = confDir + QStringLiteral("/pki/tibackup-web.pem");
        const QString defKey  = confDir + QStringLiteral("/pki/tibackup-web.key");
        if(QFile::exists(defCert) && QFile::exists(defKey))
        {
            w.tlsCert = defCert;
            w.tlsKey  = defKey;
        }
    }
    return w;
}

QString readPem(const QString &path)
{
    QFile f(path);
    if(!f.open(QIODevice::ReadOnly))
    {
        qWarning("tiBackup web UI: cannot read %s: %s", qPrintable(path), qPrintable(f.errorString()));
        return QString();
    }
    return QString::fromLatin1(f.read(256 * 1024));
}

QByteArray helloFrame()
{
    const WebConfig w = readWebConfig();

    QJsonObject web;
    web["bind"]    = w.bind;
    web["port"]    = w.port;
    web["docroot"] = w.docroot;

    // "enabled" stays true when a configured file is unreadable: the web process
    // then refuses to start instead of silently falling back to plain HTTP.
    QJsonObject tls;
    tls["enabled"] = w.tls();
    if(w.tls())
    {
        tls["cert"] = readPem(w.tlsCert);
        tls["key"]  = readPem(w.tlsKey);
    }

    QJsonObject o;
    o["type"]     = QStringLiteral("hello");
    o["protocol"] = ipc::kProtocolVersion;
    o["version"]  = QStringLiteral(TIBACKUP_VERSION);
    o["web"]      = web;
    o["tls"]      = tls;
    return ipc::encode(o);
}

bool methodFromString(const QString &s, ApiMethod &out)
{
    if(s == QLatin1String("GET"))         out = ApiMethod::Get;
    else if(s == QLatin1String("POST"))   out = ApiMethod::Post;
    else if(s == QLatin1String("PUT"))    out = ApiMethod::Put;
    else if(s == QLatin1String("DELETE")) out = ApiMethod::Delete;
    else return false;
    return true;
}

} // namespace

IpcServer::IpcServer(backupManager *manager, QObject *parent)
    : QObject(parent)
{
    tiConfMain cfg;

    bool ttlOk = false;
    int ttl = cfg.getValue("web/session_ttl").toInt(&ttlOk);
    if(!ttlOk || ttl <= 0)
        ttl = 3600;

    m_sessions   = std::make_unique<SessionStore>(ttl);
    m_dispatcher = std::make_unique<ApiDispatcher>();
    m_api        = std::make_unique<ApiRouter>(m_dispatcher.get(), manager, m_sessions.get());
    m_api->registerRoutes();

    m_listening = listen();
    if(!m_listening)
    {
        qCritical("tiBackup web interface is unavailable; backups are not affected");
        std::cerr << "tiBackup web interface is unavailable, see the log" << std::endl;
        return;
    }

    m_events = std::make_unique<EventHub>(manager, cfg.getValue("paths/logs").toString() + "/tibackup.log");
    connect(m_events.get(), &EventHub::event, this, &IpcServer::onEvent);

    qInfo("tiBackup waiting for the web UI process on %s", qPrintable(m_server->fullServerName()));
    std::cout << "tiBackup waiting for the web UI process on "
              << m_server->fullServerName().toStdString() << std::endl;

    // Plain HTTP on anything but loopback exposes the admin password and the
    // session cookie in clear text on the wire. Warn here so it shows up in the
    // tiBackup log.
    const WebConfig w = readWebConfig();
    const bool loopback = w.bind.startsWith(QLatin1String("127.")) || w.bind == QLatin1String("::1");
    if(!w.tls() && !loopback)
        qWarning("tiBackup web UI: serving plain HTTP on non-loopback address %s - "
                 "admin password and session cookie travel in clear text; set web/tls_cert + web/tls_key",
                 qPrintable(w.bind));
}

IpcServer::~IpcServer()
{
    // Sockets outlive the members their handlers use, so detach them first.
    for(QLocalSocket *s : m_peers.keys())
        s->disconnect(this);
}

bool IpcServer::listen()
{
    // Resolve who may connect. Fail closed: without the dedicated user there is no
    // web interface, rather than one that is open to somebody else.
    gid_t webGid = static_cast<gid_t>(-1);
    if(::geteuid() == 0)
    {
        QByteArray user = qgetenv("TIBACKUP_WEB_USER");   // dev/CI only
        if(user.isEmpty())
            user = kWebUser;

        struct passwd pwd;
        struct passwd *res = nullptr;
        std::vector<char> buf(16384);
        if(getpwnam_r(user.constData(), &pwd, buf.data(), buf.size(), &res) != 0 || res == nullptr)
        {
            qCritical("tiBackup web interface: system user '%s' does not exist", user.constData());
            return false;
        }
        m_webUid = pwd.pw_uid;
        webGid   = pwd.pw_gid;
    }
    else
    {
        m_webUid = ::geteuid();   // unprivileged development run: same user only
    }

    const QString path = ipc::socketPath();
    const QByteArray nativePath = QFile::encodeName(path);

    // Our umask is 077, but the web user has to be able to enter the directory.
    // systemd normally creates it (RuntimeDirectory=).
    const QString dir = QFileInfo(path).absolutePath();
    if(!QFileInfo::exists(dir))
    {
        if(!QDir().mkpath(dir) || ::chmod(QFile::encodeName(dir).constData(), 0755) != 0)
        {
            qCritical("tiBackup web interface: cannot create %s", qPrintable(dir));
            return false;
        }
    }

    // Only clear away a STALE socket, never the one of a daemon that is running.
    QLocalSocket probe;
    probe.connectToServer(path);
    if(probe.waitForConnected(500))
    {
        qCritical("tiBackup web interface: %s is in use, is another daemon running?", qPrintable(path));
        return false;
    }
    QLocalServer::removeServer(path);

    // Created 0600 under our umask; opened up for exactly one group afterwards.
    m_server = new QLocalServer(this);
    connect(m_server, &QLocalServer::newConnection, this, &IpcServer::onNewConnection);
    if(!m_server->listen(path))
    {
        qCritical("tiBackup web interface: cannot listen on %s: %s",
                  qPrintable(path), qPrintable(m_server->errorString()));
        return false;
    }
    if(::geteuid() == 0 &&
       (::chown(nativePath.constData(), 0, webGid) != 0 || ::chmod(nativePath.constData(), 0660) != 0))
    {
        qCritical("tiBackup web interface: cannot set permissions on %s: %s",
                  qPrintable(path), std::strerror(errno));
        m_server->close();
        return false;
    }
    return true;
}

bool IpcServer::peerAllowed(QLocalSocket *socket) const
{
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if(::getsockopt(static_cast<int>(socket->socketDescriptor()), SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0)
    {
        qWarning("tiBackup web interface: cannot identify peer: %s", std::strerror(errno));
        return false;
    }
    if(cred.uid != m_webUid)
    {
        qWarning("tiBackup web interface: rejected connection from uid %u (pid %d)",
                 static_cast<unsigned>(cred.uid), static_cast<int>(cred.pid));
        return false;
    }
    return true;
}

void IpcServer::onNewConnection()
{
    while(QLocalSocket *socket = m_server->nextPendingConnection())
    {
        if(!peerAllowed(socket))
        {
            socket->abort();
            socket->deleteLater();
            continue;
        }

        m_peers.insert(socket, Peer());
        connect(socket, &QLocalSocket::readyRead, this, [this, socket]() { onReadyRead(socket); });
        connect(socket, &QLocalSocket::disconnected, this, [this, socket]() {
            m_peers.remove(socket);
            socket->deleteLater();
        });

        socket->write(helloFrame());
        if(socket->bytesAvailable() > 0)
            onReadyRead(socket);
    }
}

void IpcServer::onReadyRead(QLocalSocket *socket)
{
    auto it = m_peers.find(socket);
    if(it == m_peers.end())
        return;
    it->reader.append(socket->readAll());

    ipc::Frame frame;
    for(;;)
    {
        // Look the peer up again each round: handling a frame may have dropped it.
        it = m_peers.find(socket);
        if(it == m_peers.end())
            return;

        switch(it->reader.next(frame))
        {
        case ipc::FrameReader::Result::NeedMore:
            return;
        case ipc::FrameReader::Result::Error:
            qWarning("tiBackup web interface: protocol violation, dropping connection");
            socket->abort();
            return;
        case ipc::FrameReader::Result::Ready:
            onFrame(socket, frame);
            break;
        }
    }
}

void IpcServer::onFrame(QLocalSocket *socket, const ipc::Frame &frame)
{
    const QString type = frame.header["type"].toString();
    const qint64  id   = frame.header["id"].toInteger();

    if(type == QLatin1String("request"))
    {
        onRequest(socket, frame);
    }
    else if(type == QLatin1String("subscribe"))
    {
        const QString token = frame.header["session"].toString();
        const bool ok = m_sessions->validate(token);
        if(ok)
            m_peers[socket].subscriptions.insert(id, token);

        QJsonObject o;
        o["type"] = QStringLiteral("subscribed");
        o["id"]   = id;
        o["ok"]   = ok;
        socket->write(ipc::encode(o));
    }
    else if(type == QLatin1String("unsubscribe"))
    {
        m_peers[socket].subscriptions.remove(id);
    }
    else
    {
        qWarning("tiBackup web interface: unknown message type, dropping connection");
        socket->abort();
    }
}

void IpcServer::onRequest(QLocalSocket *socket, const ipc::Frame &frame)
{
    const QJsonObject &h = frame.header;
    const qint64 id = h["id"].toInteger();

    // Handlers may answer asynchronously, after the peer is gone.
    const QPointer<QLocalSocket> peer(socket);
    const auto reply = [peer, id](const ApiResponse &resp) {
        if(!peer || peer->state() != QLocalSocket::ConnectedState)
            return;
        QJsonObject o;
        o["type"]   = QStringLiteral("response");
        o["id"]     = id;
        o["status"] = static_cast<int>(resp.status);
        if(resp.sessionAction != ApiResponse::SessionAction::None)
        {
            const bool set = resp.sessionAction == ApiResponse::SessionAction::Set;
            QJsonObject s;
            s["action"] = set ? QStringLiteral("set") : QStringLiteral("clear");
            if(set)
            {
                s["token"]  = resp.sessionToken;
                s["maxAge"] = resp.sessionMaxAge;
            }
            o["session"] = s;
        }
        peer->write(ipc::encode(o, resp.body));
    };

    ApiRequest req;
    if(!methodFromString(h["method"].toString(), req.method))
    {
        ApiResponse r;
        r.status = ApiStatus::MethodNotAllowed;
        r.body   = "{\"error\":\"method not allowed\"}";
        reply(r);
        return;
    }
    req.path         = h["path"].toString();
    req.queryItems   = QUrlQuery(h["query"].toString());
    req.sessionToken = h["session"].toString();
    req.csrfToken    = h["csrf"].toString();
    req.clientId     = h["client"].toString();
    req.payload      = frame.body;

    m_dispatcher->dispatch(req, reply);
}

void IpcServer::onEvent(const QByteArray &payload)
{
    for(auto it = m_peers.begin(); it != m_peers.end(); ++it)
    {
        QLocalSocket *socket = it.key();
        QJsonArray ids;
        for(auto sub = it->subscriptions.begin(); sub != it->subscriptions.end();)
        {
            // The stream ends with the session (logout or idle timeout).
            if(m_sessions->peek(sub.value()))
            {
                ids.append(sub.key());
                ++sub;
                continue;
            }
            QJsonObject o;
            o["type"] = QStringLiteral("unsubscribed");
            o["id"]   = sub.key();
            socket->write(ipc::encode(o));
            sub = it->subscriptions.erase(sub);
        }

        if(ids.isEmpty())
            continue;
        QJsonObject o;
        o["type"] = QStringLiteral("event");
        o["ids"]  = ids;
        socket->write(ipc::encode(o, payload));
    }
}
