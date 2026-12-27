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

#ifndef APIROUTER_H
#define APIROUTER_H

class ApiDispatcher;
class ApiRequest;
class backupManager;
class SessionStore;

// Registers all /api/* routes on the ApiDispatcher and maps them to the in-process
// lib/config/backupManager calls. Runs in the root daemon; requests arrive from the
// unprivileged tibackup-web process and are untrusted. Every route except the
// public auth endpoints is gated by a valid session; unsafe methods also require
// the session's CSRF token.
class ApiRouter
{
public:
    ApiRouter(ApiDispatcher *dispatcher, backupManager *manager, SessionStore *sessions);

    void registerRoutes();

private:
    // --- auth helpers --------------------------------------------------------
    bool isAuthed(const ApiRequest &req) const;   // valid session
    bool csrfOk(const ApiRequest &req) const;     // matching CSRF token

    void registerAuthRoutes();
    void registerReadRoutes();
    void registerWriteRoutes();

    ApiDispatcher *m_dispatcher;
    backupManager *m_manager;
    SessionStore  *m_sessions;
};

#endif // APIROUTER_H
