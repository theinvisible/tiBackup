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

#ifndef IPCSERVER_H
#define IPCSERVER_H

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>

#include <memory>

#include <sys/types.h>

#include "ipc/frame.h"

class QLocalServer;
class QLocalSocket;
class ApiDispatcher;
class ApiRouter;
class EventHub;
class SessionStore;
class backupManager;

// The root daemon's only interface to the web UI: a local Unix socket that accepts
// the unprivileged tibackup-web process and nobody else (file permissions plus a
// peer-credential check). The daemon itself opens no network port.
//
// On connect the peer receives everything it needs to serve the UI (bind address,
// port, docroot, TLS cert + key), so main.conf and the key can stay root-only.
// Authentication, sessions, CSRF and input validation all happen on this side.
class IpcServer : public QObject
{
    Q_OBJECT
public:
    explicit IpcServer(backupManager *manager, QObject *parent = nullptr);
    ~IpcServer() override;

    bool isListening() const { return m_listening; }

private:
    struct Peer
    {
        ipc::FrameReader       reader{ipc::kMaxRequestHeader, ipc::kMaxRequestBody};
        QHash<qint64, QString> subscriptions;   // id -> session token
    };

    bool listen();
    bool peerAllowed(QLocalSocket *socket) const;
    void onNewConnection();
    void onReadyRead(QLocalSocket *socket);
    void onFrame(QLocalSocket *socket, const ipc::Frame &frame);
    void onRequest(QLocalSocket *socket, const ipc::Frame &frame);
    void onEvent(const QByteArray &payload);

    QLocalServer *m_server = nullptr;
    bool          m_listening = false;
    uid_t         m_webUid = static_cast<uid_t>(-1);

    QHash<QLocalSocket *, Peer> m_peers;

    std::unique_ptr<SessionStore>  m_sessions;
    std::unique_ptr<ApiDispatcher> m_dispatcher;
    std::unique_ptr<ApiRouter>     m_api;
    std::unique_ptr<EventHub>      m_events;
};

#endif // IPCSERVER_H
