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

#ifndef BACKENDCLIENT_H
#define BACKENDCLIENT_H

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QLocalSocket>
#include <QObject>
#include <QString>
#include <QTimer>

#include <functional>

#include "ipc/frame.h"

// The web process's connection to the root daemon (see ipc/frame.h). Keeps trying
// until the daemon is up; once established, losing the connection is final and
// reported through lost().
class BackendClient : public QObject
{
    Q_OBJECT
public:
    using ResponseHandler = std::function<void(const QJsonObject &header, const QByteArray &body)>;

    explicit BackendClient(QObject *parent = nullptr);
    ~BackendClient() override;

    void start();

    // `header` carries the request fields; type and id are filled in here.
    void request(QJsonObject header, const QByteArray &body, ResponseHandler handler);

    // Asks for the live event stream on behalf of a browser session. Answered by
    // subscribed(); returns the id used in the signals below.
    qint64 subscribe(const QString &session);
    void   unsubscribe(qint64 id);

signals:
    void ready(const QJsonObject &hello);
    void lost(const QString &reason);
    void subscribed(qint64 id, bool ok);
    void unsubscribed(qint64 id);
    void event(qint64 id, const QByteArray &payload);

private:
    void onReadyRead();
    void onFrame(const ipc::Frame &frame);
    void fail(const QString &reason);

    QLocalSocket     m_socket;
    QTimer           m_retry;
    ipc::FrameReader m_reader{ipc::kMaxResponseHeader, ipc::kMaxResponseBody};
    bool             m_waitingLogged = false;
    bool             m_ready = false;
    bool             m_failed = false;
    qint64           m_nextId = 1;

    QHash<qint64, ResponseHandler> m_pending;
};

#endif // BACKENDCLIENT_H
