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

#ifndef IPC_FRAME_H
#define IPC_FRAME_H

#include <QByteArray>
#include <QJsonObject>
#include <QString>

// Wire protocol between the root daemon (tiBackup) and the unprivileged web
// front end (tibackup-web), spoken over a local Unix socket.
//
// Frame:  u32 headerLen | u32 bodyLen | header (JSON object) | body (raw bytes)
// (lengths big-endian). The header's "type" selects the message:
//
//   daemon -> web   hello         {protocol, version, web:{bind,port,docroot},
//                                  tls:{enabled,cert,key}}   (sent once on connect)
//   web -> daemon   request       {id, method, path, query, session, csrf, client} + body
//   daemon -> web   response      {id, status, session?:{action,token,maxAge}}     + body
//   web -> daemon   subscribe     {id, session}
//   daemon -> web   subscribed    {id, ok}
//   web -> daemon   unsubscribe   {id}
//   daemon -> web   unsubscribed  {id}          (session expired / logged out)
//   daemon -> web   event         {ids:[...]} + body (JSON payload for the browser)
//
// The daemon does not trust its peer: everything the web side sends is subject to
// the size limits below and to the session/CSRF checks in the API layer.
namespace ipc {

inline constexpr int     kProtocolVersion   = 1;

// Limits for frames arriving at the (root) daemon.
inline constexpr quint32 kMaxRequestHeader  = 64 * 1024;
inline constexpr quint32 kMaxRequestBody    = 4 * 1024 * 1024;

// Limits for frames arriving at the web process. Generous: "Load full log" returns
// up to 64 MB of text, which JSON escaping can inflate several times over.
inline constexpr quint32 kMaxResponseHeader = 1024 * 1024;
inline constexpr quint32 kMaxResponseBody   = 512u * 1024 * 1024;

// Socket path; TIBACKUP_WEB_SOCKET overrides it (dev/CI only).
QString socketPath();

struct Frame
{
    QJsonObject header;
    QByteArray  body;
};

QByteArray encode(const QJsonObject &header, const QByteArray &body = QByteArray());

// Incremental frame parser. Once it returned Error the stream is out of sync and
// the connection must be dropped.
class FrameReader
{
public:
    enum class Result { NeedMore, Ready, Error };

    FrameReader(quint32 maxHeader, quint32 maxBody)
        : m_maxHeader(maxHeader), m_maxBody(maxBody) {}

    void   append(const QByteArray &data) { m_buf.append(data); }
    Result next(Frame &out);

private:
    QByteArray m_buf;
    quint32    m_maxHeader;
    quint32    m_maxBody;
    bool       m_failed = false;
};

} // namespace ipc

#endif // IPC_FRAME_H
