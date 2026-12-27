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

#ifndef WEBFRONTEND_H
#define WEBFRONTEND_H

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>

class BackendClient;
class QAbstractHttpServer;
class QHttpServerRequest;
class QHttpServerResponder;
class QWebSocket;

// Network side of the web UI: terminates TLS/HTTP, serves the static SPA, relays
// /api/* to the root daemon and pushes its live events over a WebSocket at /ws.
// Runs unprivileged and takes no access decisions of its own - whether a session
// may do something is decided by the daemon.
class WebFrontend : public QObject
{
    Q_OBJECT
public:
    // `hello` is the daemon's greeting with the web and TLS configuration.
    WebFrontend(BackendClient *backend, const QJsonObject &hello, QObject *parent = nullptr);

    // Failed may go away by itself (port in use), Misconfigured needs an admin.
    enum class ListenResult { Ok, Failed, Misconfigured };
    ListenResult listen();

private:
    ListenResult bindServer(const QString &bindAddr, quint16 port);
    void setupWebSocket();

    // Everything goes through here; the responder may be kept for a later reply.
    // `peer`, if given, is the object the responder depends on without tracking it
    // (Qt 6.4): once it is gone the responder must not be used any more.
    void handle(const QHttpServerRequest &request, QHttpServerResponder &&responder,
                QObject *peer = nullptr);
    void relayApi(const QHttpServerRequest &request, QHttpServerResponder &&responder, QObject *peer);
    void serveStatic(const QHttpServerRequest &request, QHttpServerResponder &responder);

    void acceptPending();
    void dropSocket(qint64 id, bool unauthorized);

    BackendClient *m_backend;
    QAbstractHttpServer *m_http;
    QJsonObject    m_config;           // hello["web"]
    QByteArray     m_tlsCert;          // PEM
    QByteArray     m_tlsKey;
    QString        m_version;
    QString        m_docroot;
    bool           m_tls = false;

    struct Client
    {
        QWebSocket *socket = nullptr;
        bool        authorized = false;
    };
    QHash<qint64, Client> m_clients;   // by subscription id
};

#endif // WEBFRONTEND_H
