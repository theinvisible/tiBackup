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

#include "webui/backendclient.h"

#include <QJsonArray>

#include <utility>

BackendClient::BackendClient(QObject *parent)
    : QObject(parent)
{
    m_retry.setSingleShot(true);
    m_retry.setInterval(500);
    connect(&m_retry, &QTimer::timeout, this, &BackendClient::start);

    connect(&m_socket, &QLocalSocket::readyRead, this, &BackendClient::onReadyRead);
    connect(&m_socket, &QLocalSocket::disconnected, this, [this]() {
        fail(m_ready ? QStringLiteral("connection to the tiBackup daemon closed")
                     : QStringLiteral("the tiBackup daemon rejected the connection (running as the wrong user?)"));
    });
    connect(&m_socket, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
        if(m_socket.state() == QLocalSocket::ConnectedState || m_socket.state() == QLocalSocket::ClosingState)
            return;   // disconnected() follows
        if(m_ready || m_failed)
            return;
        if(!m_waitingLogged)
        {
            m_waitingLogged = true;
            qInfo("waiting for the tiBackup daemon on %s (%s)",
                  qPrintable(ipc::socketPath()), qPrintable(m_socket.errorString()));
        }
        m_retry.start();
    });
}

BackendClient::~BackendClient()
{
    // Closing the socket emits disconnected(), by then into a half-destroyed object.
    m_socket.disconnect(this);
}

void BackendClient::start()
{
    m_socket.connectToServer(ipc::socketPath());
}

void BackendClient::request(QJsonObject header, const QByteArray &body, ResponseHandler handler)
{
    const qint64 id = m_nextId++;
    header["type"] = QStringLiteral("request");
    header["id"]   = id;
    m_pending.insert(id, std::move(handler));
    m_socket.write(ipc::encode(header, body));
}

qint64 BackendClient::subscribe(const QString &session)
{
    const qint64 id = m_nextId++;
    QJsonObject o;
    o["type"]    = QStringLiteral("subscribe");
    o["id"]      = id;
    o["session"] = session;
    m_socket.write(ipc::encode(o));
    return id;
}

void BackendClient::unsubscribe(qint64 id)
{
    QJsonObject o;
    o["type"] = QStringLiteral("unsubscribe");
    o["id"]   = id;
    m_socket.write(ipc::encode(o));
}

void BackendClient::fail(const QString &reason)
{
    if(m_failed)
        return;
    m_failed = true;

    QJsonObject unavailable;
    unavailable["status"] = 503;
    const QHash<qint64, ResponseHandler> pending = std::exchange(m_pending, {});
    for(const ResponseHandler &handler : pending)
        handler(unavailable, "{\"error\":\"tiBackup daemon unavailable\"}");

    emit lost(reason);
}

void BackendClient::onReadyRead()
{
    m_reader.append(m_socket.readAll());

    ipc::Frame frame;
    for(;;)
    {
        switch(m_reader.next(frame))
        {
        case ipc::FrameReader::Result::NeedMore:
            return;
        case ipc::FrameReader::Result::Error:
            fail(QStringLiteral("protocol error on the daemon connection"));
            return;
        case ipc::FrameReader::Result::Ready:
            onFrame(frame);
            break;
        }
    }
}

void BackendClient::onFrame(const ipc::Frame &frame)
{
    const QJsonObject &h = frame.header;
    const QString type = h["type"].toString();
    const qint64  id   = h["id"].toInteger();

    if(type == QLatin1String("response"))
    {
        if(const ResponseHandler handler = m_pending.take(id))
            handler(h, frame.body);
    }
    else if(type == QLatin1String("event"))
    {
        const QJsonArray ids = h["ids"].toArray();
        for(const QJsonValue &v : ids)
            emit event(v.toInteger(), frame.body);
    }
    else if(type == QLatin1String("subscribed"))
    {
        emit subscribed(id, h["ok"].toBool());
    }
    else if(type == QLatin1String("unsubscribed"))
    {
        emit unsubscribed(id);
    }
    else if(type == QLatin1String("hello") && !m_ready)
    {
        if(h["protocol"].toInt() != ipc::kProtocolVersion)
        {
            fail(QStringLiteral("the tiBackup daemon speaks a different protocol version"));
            return;
        }
        m_ready = true;
        emit ready(h);
    }
}
