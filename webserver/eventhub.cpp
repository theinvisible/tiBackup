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

#include "webserver/eventhub.h"

#include <QFileSystemWatcher>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QJsonDocument>

#include "backupmanager.h"

namespace {

QString statusString(backupManager::backupStatus s)
{
    switch(s)
    {
    case backupManager::backupStatus::running:  return QStringLiteral("running");
    case backupManager::backupStatus::failed:   return QStringLiteral("failed");
    case backupManager::backupStatus::finished: return QStringLiteral("finished");
    case backupManager::backupStatus::standby:  return QStringLiteral("standby");
    case backupManager::backupStatus::warning:  return QStringLiteral("warning");
    case backupManager::backupStatus::waiting:  return QStringLiteral("waiting");
    }
    return QStringLiteral("standby");
}

} // namespace

EventHub::EventHub(backupManager *manager, const QString &logPath, QObject *parent)
    : QObject(parent), m_logPath(logPath)
{
    if(manager)
    {
        connect(manager, &backupManager::statusChanged, this,
            [this](const QString &name, backupManager::backupStatus s) {
                QJsonObject o;
                o["type"]   = QStringLiteral("jobStatus");
                o["name"]   = name;
                o["status"] = statusString(s);
                emit event(QJsonDocument(o).toJson(QJsonDocument::Compact));
            });
    }

    if(!m_logPath.isEmpty())
    {
        const QFileInfo fi(m_logPath);
        m_logPos = fi.exists() ? fi.size() : 0;

        m_watcher = new QFileSystemWatcher(this);
        m_watcher->addPath(fi.absolutePath());          // survive log (re)creation
        if(fi.exists())
            m_watcher->addPath(m_logPath);

        connect(m_watcher, &QFileSystemWatcher::fileChanged, this,
                [this](const QString &) { emitLogTail(); });
        connect(m_watcher, &QFileSystemWatcher::directoryChanged, this,
                [this](const QString &) {
                    if(!m_watcher->files().contains(m_logPath) && QFileInfo::exists(m_logPath))
                        m_watcher->addPath(m_logPath);
                    emitLogTail();
                });
    }
}

void EventHub::emitLogTail()
{
    QFile f(m_logPath);
    if(!f.open(QIODevice::ReadOnly))
        return;

    const qint64 size = f.size();
    if(size < m_logPos)         // file was truncated/rotated
        m_logPos = 0;
    f.seek(m_logPos);
    const QByteArray chunk = f.readAll();
    m_logPos = f.pos();
    f.close();

    const QList<QByteArray> lines = chunk.split('\n');
    for(const QByteArray &line : lines)
    {
        if(line.trimmed().isEmpty())
            continue;
        QJsonObject o;
        o["type"] = QStringLiteral("logTail");
        o["line"] = QString::fromUtf8(line);
        emit event(QJsonDocument(o).toJson(QJsonDocument::Compact));
    }
}
