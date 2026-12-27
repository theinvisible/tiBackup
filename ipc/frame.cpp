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

#include "ipc/frame.h"

#include <QJsonDocument>
#include <QtEndian>

namespace ipc {

namespace { constexpr qsizetype kPrefix = 2 * sizeof(quint32); }

QString socketPath()
{
    const QByteArray ov = qgetenv("TIBACKUP_WEB_SOCKET");
    return ov.isEmpty() ? QStringLiteral("/run/tibackup/web.sock") : QString::fromLocal8Bit(ov);
}

QByteArray encode(const QJsonObject &header, const QByteArray &body)
{
    const QByteArray h = QJsonDocument(header).toJson(QJsonDocument::Compact);

    QByteArray out(kPrefix, Qt::Uninitialized);
    qToBigEndian<quint32>(static_cast<quint32>(h.size()), out.data());
    qToBigEndian<quint32>(static_cast<quint32>(body.size()), out.data() + sizeof(quint32));
    out.reserve(kPrefix + h.size() + body.size());
    out += h;
    out += body;
    return out;
}

FrameReader::Result FrameReader::next(Frame &out)
{
    if(m_failed)
        return Result::Error;
    if(m_buf.size() < kPrefix)
        return Result::NeedMore;

    // Check the announced sizes before waiting for (and buffering) the payload.
    const quint32 hLen = qFromBigEndian<quint32>(m_buf.constData());
    const quint32 bLen = qFromBigEndian<quint32>(m_buf.constData() + sizeof(quint32));
    if(hLen > m_maxHeader || bLen > m_maxBody)
    {
        m_failed = true;
        m_buf.clear();
        return Result::Error;
    }

    const qsizetype total = kPrefix + qsizetype(hLen) + qsizetype(bLen);
    if(m_buf.size() < total)
        return Result::NeedMore;

    const QJsonDocument doc = QJsonDocument::fromJson(m_buf.mid(kPrefix, hLen));
    if(!doc.isObject())
    {
        m_failed = true;
        m_buf.clear();
        return Result::Error;
    }

    out.header = doc.object();
    out.body   = m_buf.mid(kPrefix + hLen, bLen);
    m_buf.remove(0, total);
    return Result::Ready;
}

} // namespace ipc
