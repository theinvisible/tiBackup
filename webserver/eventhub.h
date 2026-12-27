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

#ifndef EVENTHUB_H
#define EVENTHUB_H

#include <QObject>
#include <QByteArray>
#include <QString>

class QFileSystemWatcher;
class backupManager;

// Source of the live updates shown in the browser, emitted as JSON payloads:
//   {"type":"jobStatus","name":...,"status":"running|finished|failed|standby"}
//   {"type":"logTail","line":"..."}
// IpcServer forwards them to the web process for every subscription that is backed
// by a valid session; that process pushes them on over the browser's WebSocket.
//
// Must not log anything while handling a log change: that would feed itself.
class EventHub : public QObject
{
    Q_OBJECT
public:
    EventHub(backupManager *manager, const QString &logPath, QObject *parent = nullptr);

signals:
    void event(const QByteArray &payload);

private:
    void emitLogTail();

    QFileSystemWatcher *m_watcher = nullptr;
    QString             m_logPath;
    qint64              m_logPos = 0;
};

#endif // EVENTHUB_H
