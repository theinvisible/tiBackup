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

#ifndef APITYPES_H
#define APITYPES_H

#include <QByteArray>
#include <QString>
#include <QUrlQuery>

// Transport-neutral request/response types of the daemon's API. The HTTP side
// lives in the unprivileged tibackup-web process; the daemon only ever sees these
// already-parsed fields (and treats all of them as untrusted input).

enum class ApiMethod { Get, Post, Put, Delete };

enum class ApiStatus : int
{
    Ok                  = 200,
    BadRequest          = 400,
    Unauthorized        = 401,
    Forbidden           = 403,
    NotFound            = 404,
    MethodNotAllowed    = 405,
    Conflict            = 409,
    TooManyRequests     = 429,
    InternalServerError = 500,
    BadGateway          = 502,
};

class ApiRequest
{
public:
    ApiMethod  method = ApiMethod::Get;
    QString    path;           // percent-encoded, without the query
    QUrlQuery  queryItems;
    QByteArray payload;
    QString    sessionToken;   // value of the session cookie
    QString    csrfToken;      // X-CSRF-Token header
    QString    clientId;       // remote address as reported by the web process

    const QUrlQuery  &query() const { return queryItems; }
    const QByteArray &body()  const { return payload; }
};

struct ApiResponse
{
    // What the web process should do with the browser's session cookie.
    enum class SessionAction { None, Set, Clear };

    QByteArray    body;        // JSON
    ApiStatus     status = ApiStatus::Ok;

    SessionAction sessionAction = SessionAction::None;
    QString       sessionToken;
    int           sessionMaxAge = 0;
};

#endif // APITYPES_H
